// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stage 6c: Full WCN7750 SNOC Wi-Fi Driver for OPPO Pad Mini (OPD2515 / SM8845P).
//
// Uses 100% shared zero-XNU-dependency production protocol/crypto/DP codecs
// verified by Mac host unit tests (tests/wifi_host_test.cpp) and stock
// qca_cld3_wcn7750.ko ground truth:
//   - Opd2515WifiProto.h   : CE SRNG, HTC, all 13 WMI commands & events
//   - Opd2515WifiDpProto.h : WBM Idle Link, TCL Bank 0 + TCL_DATA, WBM2SW, REO, RXDMA_BUF, HTT
//   - Opd2515Wpa2.h        : IEEE 802.11 Auth/Assoc + WPA2-PSK 4-way & Group Key handshake

#include "Opd2515Wifi.h"
#include "Opd2515WifiRecoveryProto.h"
#include "Opd2515WpssProto.h"
#include "Opd2515WifiProto.h"
#include "Opd2515WifiDpProto.h"
#include "Opd2515WifiScan.h"
#include "Opd2515Wpa2.h"
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiAwdlBridge.h"
#include "Opd2515WifiDiagProto.h"
#include "Opd2515LpmProto.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <string.h>
#include <stdint.h>

extern "C" void sm8845_usbcon_printf(const char *fmt, ...);
extern "C" int  opd2515_wpss_smp2p_soc_wake(int wake);
extern "C" void opd2515_wifi_chip_wake(void);
extern "C" int  opd2515_wifi_chip_sleep(void);
extern "C" int  opd2515_wpss_restart(void);
extern "C" bool opd2515_sys_asleep(void);
extern "C" uint32_t opd2515_quiet_delay_ms(uint32_t mult);
extern "C" int  opd2515_lpm_is_sleeping(void);
extern "C" int  opd2515_wpss_is_fatal(void);
extern "C" void opd2515_wpss_dump_crash_reason(void);
extern "C" uint32_t opd2515_rpmh_get_done0_count(void);

// kern.opd2515.wifi_sleep_dtim: in a system sleep the firmware wakes for one DTIM beacon out of this many. 0 chooses, see sleepDtim().
// Broadcast frames after the skipped ones are lost, unicast ones wait in the access point.
volatile uint32_t opd2515_wifi_sleep_dtim = 0u;

namespace {

using namespace opd2515_wmi;
using namespace opd2515_dp;
using opd2515_wpa2::Wpa2Session;
using opd2515_wpa2::EapolAction;
using opd2515_wpa2::deriveWpa2Pmk;
using opd2515_wpa2::hmacSha1;
using opd2515_wpa2::wpa2InitSession;
using opd2515_wpa2::wpa2ProcessEapol;
using opd2515_wpa2::buildAuthReqFrame;
using opd2515_wpa2::parseAuthRespFrame;
using opd2515_wpa2::buildAssocReqFrame;
using opd2515_wpa2::parseAssocRespFrame;
using opd2515_wpa2::parseRsnGroupCipher;

// ---- Gunyah EL2 ISV=1 single-instruction MMIO primitives ----
__attribute__((noinline))
uint32_t barRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void barWr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(val), "r"(a) : "memory");
}

void wifiCleanInvDcache(const void *p, uint32_t len) {
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~63ULL;
    uintptr_t e = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < e; a += 64u) __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
}

uint64_t wifiNowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000000ULL;
}

uint64_t wifiNowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000ULL;
}

// ---- CB78 DMA pool layout (0xb0000000..0xb07fffff, 8 MiB, zero overlaps) ----
constexpr uint32_t kOffCeRingsBase  = 0x120000u; // 8 CE rings * 4 KiB
constexpr uint32_t kOffCePtrShadow  = 0x128000u; // 4 KiB CE HW HP/TP shadows (64B stride)

// DP SRNG rings (0x131000..0x14ffff + larger TX/WBM_IDLE rings @ 0x220000..0x233fff)
constexpr uint32_t kOffRingSw2Wbm   = 0x131000u; //   64 * 32B =  2 KiB
constexpr uint32_t kOffRingReo2Sw1  = 0x136000u; //  512 * 32B = 16 KiB (RX dest)
constexpr uint32_t kOffRingReoExc   = 0x260000u; //  512 * 32B = 16 KiB (RX exc + AWDL RAW)
constexpr uint32_t kOffRingWbm2Sw3  = 0x13b000u; //  256 * 32B =  8 KiB (RX rel)
constexpr uint32_t kOffRingReoReinj = 0x13d000u; //   64 * 32B =  2 KiB
constexpr uint32_t kOffRingReoCmd   = 0x13e000u; //   64 * 40B =  2.5 KiB
constexpr uint32_t kOffRingReoSt    = 0x13f000u; //   64 *112B =  7 KiB
constexpr uint32_t kOffRingRxdmaBuf    = 0x141000u; // 512 *  8B =  4 KiB (LMAC ring_id=5 refill)
constexpr uint32_t kOffRingMgmtRx      = 0x142000u; // 128 *  8B =  1 KiB (LMAC MGMT_RX_SRNG ring_num=4)
constexpr uint32_t kOffRingRxdmaMacBuf = 0x143000u; // 512 *  8B =  4 KiB (LMAC ring_id=0 RXDMA_MAC_BUF)

constexpr uint32_t kOffDpPtrShadow  = 0x150000u; // 4 KiB DP HW HP/TP shadows (64B stride)
constexpr uint32_t kOffReoQdescs    = 0x164000u; // 128B (TID16) + 16 * 512B (TID0..15) = 8320 B REO qdescs

constexpr uint32_t kOffCe2RxBufs    = 0x180000u; // 64 * 4096 B = 256 KiB
// Reserve a 200-slot (100 KiB) pool of 512 B REO queue descriptors for STA joins
// and ADDBA/DELBA renegotiations so WCN7750 REO never reuses a live cached qdesc.
constexpr uint32_t kFreshReoBase = 0x167000u;
constexpr uint32_t kFreshReoStride = 512u;
constexpr uint32_t kFreshReoCount = (kOffCe2RxBufs - kFreshReoBase) / kFreshReoStride;
static_assert(kOffReoQdescs + 8320u <= kFreshReoBase, "REO pool overlaps station queues");
constexpr uint32_t kOffCe1RxBufs    = 0x1c0000u; // 32 * 2048 B =  64 KiB
constexpr uint32_t kOffCe7RxBufs    = 0x1d0000u; // 32 * 2048 B =  64 KiB
constexpr uint32_t kOffCe3TxBufs    = 0x1e0000u; // 32 * 4096 B = 128 KiB
constexpr uint32_t kOffCe4TxBufs    = 0x200000u; // 64 *  512 B =  32 KiB

constexpr uint32_t kOffRingTcl0     = 0x220000u; // 1024 * 32B = 32 KiB (TX data)
constexpr uint32_t kOffRingWbm2Sw0  = 0x228000u; // 1024 * 32B = 32 KiB (TX comp)
constexpr uint32_t kOffRingWbmIdle  = 0x230000u; // 2048 *  8B = 16 KiB (ring_id=0x78, 1024 link descs < 2047)
constexpr uint32_t kOffAwdlReoQdescs     = 0x240000u; // 8 AWDL peers * 12 KiB = 96 KiB (0x240000..0x257fff)
constexpr uint32_t kMgmtTxBufCount       = 32u;
constexpr uint32_t kAwdlOffchanBufCount  = 32u;
constexpr uint32_t kOffMgmtTxBufs        = 0x264000u; // 32 * 2048 B = 64 KiB Mgmt TX DMA buffers (0x264000..0x273fff)
constexpr uint32_t kOffAwdlOffchanTxBufs = 0x274000u; // 32 * 2048 B = 64 KiB (WMI_OFFCHAN_DATA_TX_SEND 0x7009)
constexpr uint32_t kOffAwdlLongTxBufs    = 0x284000u; // 14 * 8192 B = 112 KiB, frames of 0x7009 that do not fit there
constexpr uint32_t kAwdlLongTxCount      = 14u;
constexpr uint32_t kAwdlLongTxStride     = 8192u;
constexpr uint32_t kAwdlRawBufBytes      = 1600u;
constexpr uint32_t kAwdlHwMaxPeers       = 8u;
constexpr uint32_t kAwdlReoPeerStride    = 0x3000u;   // 12 KiB per peer (> 8320 B for TID16 + TID0..15)

constexpr uint32_t kDpTxCount       = 1024u;
constexpr uint32_t kDpRxCount       = 512u;
constexpr uint32_t kWbmLinkCount    = 1024u;
constexpr uint32_t kDpBufStride     = 2048u;
constexpr uint32_t kOffDpRxBufs     = 0x2a0000u; //  512 * 2048 B = 1024 KiB
static_assert(kOffRingReoExc + 512u * 32u <= kOffMgmtTxBufs, "Mgmt TX bufs overlap REO_EXC");
static_assert(kOffMgmtTxBufs + kMgmtTxBufCount * 2048u <= kOffAwdlOffchanTxBufs, "Mgmt TX bufs overlap AWDL offchan TX bufs");
static_assert(kOffAwdlOffchanTxBufs + kAwdlOffchanBufCount * 2048u <= kOffAwdlLongTxBufs, "AWDL offchan TX bufs overlap the long ones");
static_assert(kOffAwdlLongTxBufs + kAwdlLongTxCount * kAwdlLongTxStride <= kOffDpRxBufs, "long AWDL TX bufs overlap DP RX bufs");
static_assert(opd2515_awdl::kAwdlUniScratch <= kAwdlLongTxStride, "the longest A-MSDU fits in one buffer");
constexpr uint32_t kOffWbmLinkDescs = 0x3a0000u; // 1024 *  128 B =  128 KiB

constexpr uint32_t kMgmtRxBufStride = 4096u;     // 4 KiB-aligned slots (holds 3520 B MGMT_RX_SRNG bufs)
constexpr uint32_t kOffMgmtRxBufs   = 0x400000u; // 128 * 4096 B = 512 KiB
constexpr uint32_t kOffHostMemPool  = 0x480000u; // 1.5 MiB for WMI host_mem_chunks
constexpr uint32_t kHostMemPoolSz   = 0x180000u;
constexpr uint32_t kOffDpTxBufs     = 0x600000u; // 1024 * 2048 B = 2048 KiB (0x600000..0x7fffff)

constexpr uint32_t kShadowBaseOff   = 0x000504u;
constexpr uint32_t kMsiIovaAddr     = 0xb0000040u;

inline uint32_t ceSrcR0(uint32_t p)   { return 0x100000u + p * 0x2000u; }
inline uint32_t ceSrcR2(uint32_t p)   { return 0x100400u + p * 0x2000u; }
inline uint32_t ceDstR0(uint32_t p)   { return 0x101000u + p * 0x2000u; }
inline uint32_t ceDstR2(uint32_t p)   { return 0x101400u + p * 0x2000u; }
inline uint32_t ceDstStR0(uint32_t p) { return 0x101058u + p * 0x2000u; }
inline uint32_t ceDstStR2(uint32_t p) { return 0x101408u + p * 0x2000u; }

enum DoorbellMode : uint32_t {
    kDbDirect = 0,
    kDbShadow = 1,
    kDbBoth   = 2,
};

struct SrngRing {
    uint32_t pipe;
    bool     isDst;
    uint32_t r0;
    uint32_t r2;
    uint32_t shadowIdx;
    uint32_t nent;
    uint32_t esz;
    uint32_t ringSizeWords;
    uint32_t ringId;
    uint8_t *ringVa;
    uint64_t ringIova;
    uint32_t *hwPtrVa;
    uint64_t hwPtrIova;
    uint32_t hp;
    uint32_t tp;
    RingHead head;      // rings the chip fills
};

struct CeTxPipe {
    SrngRing src;
    uint8_t *bufVa;
    uint64_t bufIova;
    uint32_t bufStride;
    uint32_t maxPkt;
    uint32_t swIdx;
    uint32_t txCount;
};

struct CeRxPipe {
    SrngRing dst;
    SrngRing status;
    uint8_t *bufVa;
    uint64_t bufIova;
    uint32_t bufStride;
    uint32_t maxPkt;
    uint32_t swPostIdx;
    uint32_t swReapIdx;
    uint32_t rxCount;
    bool     loggedHpMismatch;
};

struct HostMemReq {
    uint32_t reqId;
    uint32_t unitSize;
    uint32_t numUnitInfo;
    uint32_t numUnits;
};

using opd2515_a80211::kDefaultScanFreqs;
using opd2515_a80211::kDefaultScanFreqCount;

struct PendingScanReq {
    uint32_t requestSeq;
    bool     pending;
    bool     passive;
    bool     wildcard;
    uint8_t  numSsids;
    uint8_t  ssids[10][32];
    uint8_t  ssidLens[10];
    uint32_t freqs[64];
    uint32_t numFreqs;
};

struct PendingConnectReq {
    bool     pending;
    uint32_t gen;
    uint8_t  ssid[32];
    uint8_t  ssidLen;
    uint8_t  bssid[6];
    bool     hasBssid;
    char     pass[65];
    uint32_t passLen;
    bool     isRawPmk;
};

struct WifiCtrlState {
    IOLock *lock = nullptr;
    IOLock *txLock = nullptr;
    IOMemoryMap *barMap = nullptr;
    volatile uint8_t *barVa = nullptr;
    Opd2515WifiHwInfo hw = {};

    DoorbellMode dbMode = kDbDirect;
    bool disableCreditFlow = false;
    uint32_t vdevPdevId = 0u; // legacy pdev_id = 0 verified from qca_cld3_wcn7750.ko

    volatile bool workerStarted = false;
    volatile bool autoInitDone = false;
    volatile bool ceReady = false;
    bool htcReady = false;
    bool wmiSvcReady = false;
    bool wmiReady = false;
    bool chanListSent = false;
    bool vdevCreated = false;
    bool umacDpReady = false;
    bool dpReady = false;
    bool httVerOk = false;
    bool traceEvents = false;
    volatile uint32_t diagDumpQuota = 0u;
    volatile uint32_t statsEvtSeq = 0u;
    volatile uint32_t tempEvtSeq = 0u;
    volatile uint32_t tsfEvtSeq = 0u;
    WmiVdevTsfReport  lastTsfReport = {};
    uint64_t          lastTsfCntvct = 0u;
    uint64_t          lastTsfCntfrq = 0u;
    uint32_t ce7RxCount = 0u;
    RegChanListCcSummary lastRegCc = {};
    uint32_t lastRegCcLen = 0u;
    uint8_t  lastRegCcRaw[256] = {};
    uint8_t  ce7Scratch[256] = {};

    // CE pipes
    CeRxPipe ce1;
    CeRxPipe ce2;
    CeTxPipe ce3;
    CeTxPipe ce4;
    CeRxPipe ce7;

    // DP SRNGs
    SrngRing dpWbmIdle;
    SrngRing dpSw2Wbm;
    SrngRing dpTcl0;
    SrngRing dpWbm2Sw0;
    SrngRing dpReo2Sw1;
    SrngRing dpReoExc;
    SrngRing dpWbm2Sw3;
    SrngRing dpReoReinj;
    SrngRing dpReoCmd;
    SrngRing dpReoSt;

    // LMAC RXDMA_BUF refill ring (htt_ring_id=5, host writes HP to DMA word)
    uint8_t  *rxdmaRingVa = nullptr;
    uint64_t  rxdmaRingIova = 0u;
    uint32_t *rxdmaHpVa = nullptr;
    uint64_t  rxdmaHpIova = 0u;
    uint32_t *rxdmaTpVa = nullptr;
    uint64_t  rxdmaTpIova = 0u;
    uint32_t  rxdmaHp = 0u;
    uint32_t  rxdmaReplenished = 0u;

    // LMAC RXDMA_MAC_BUF ring (htt_ring_id=0, SW_TO_HW, pdev_id=1; unlocks FW rx_ctxt+0x2bc -> 0x00200080)
    uint8_t  *rxdmaMacRingVa = nullptr;
    uint64_t  rxdmaMacRingIova = 0u;
    uint32_t *rxdmaMacHpVa = nullptr;
    uint64_t  rxdmaMacHpIova = 0u;
    uint32_t *rxdmaMacTpVa = nullptr;
    uint64_t  rxdmaMacTpIova = 0u;

    // LMAC MGMT_RX_SRNG ring (hal_ring_type=14, ring_num=4, htt_ring_id=0x0f, 128 entries)
    bool      mgmtRxSrngReady = false;
    uint8_t  *mgmtRxRingVa = nullptr;
    uint64_t  mgmtRxRingIova = 0u;
    uint32_t *mgmtRxHpVa = nullptr;
    uint64_t  mgmtRxHpIova = 0u;
    uint32_t *mgmtRxTpVa = nullptr;
    uint64_t  mgmtRxTpIova = 0u;
    uint32_t  mgmtRxHp = 0u;
    uint32_t  mgmtRxReapIdx = 0u;
    uint32_t  mgmtRxAllocIdx = 0u;
    uint32_t  mgmtRxSrngReapCount = 0u;
    uint32_t  mgmtRxSrngReapEvts = 0u;
    uint32_t  mgmtRxSrngOtherLogged = 0u;

    // DP TX/RX buffer pools
    TxSlots<kDpTxCount> txSlots = {}; // protected by txLock
    // Reports for AwdlUniQueue. The ring is reaped with txLock held and the queue needs gWifi.lock, so the worker carries them
    // over. One of the two locks is never taken while the other is held.
    TxReports<128u> awdlRingRep = {}; // more than AwdlUniQueue has frames out; this and the next two are protected by txLock
    opd2515_awdl::AwdlRecentTx awdlRecentTx = {};
    TxFormatMeter awdlTxFormat = {};               // this and the next two are protected by txLock too
    opd2515_awdl::AwdlTclPeerFailTracker awdlPeerFail = {}; // `txmode 4`
    opd2515_awdl::AwdlPathTally awdlPaths = {};       // frames on the ring; those for AwdlUniQueue are in awdlQueuePaths
    uint64_t dpTxOk = 0u;
    uint64_t dpTxComp = 0u;
    uint64_t dpTxDrop = 0u;
    uint64_t dpRxOk = 0u;
    uint64_t dpRxExc = 0u;
    uint64_t dpRxRel = 0u;
    uint64_t dpRxErr = 0u;
    uint64_t dpRxLinkDescs = 0u;
    uint32_t dpRxErrLogged = 0u;
    uint32_t dpRxKeysNonEapolLogged = 0u;
    uint32_t dpWbmRelLogged = 0u;
    uint32_t eapolRxCount = 0u;
    opd2515_wpa2::EapolSource eapolFrom = {};
    uint32_t eapolTxCount = 0u;
    uint16_t dpReoCmdSeq = 1u;
    uint32_t dpReoAddbaCount = 0u;
    uint32_t dpReoAddbaSent = 0u;
    uint32_t dpReoAddbaLogged = 0u;
    uint32_t rxAddbaReqCount = 0u;
    uint32_t rxAddbaRespSent = 0u;
    uint32_t rxAddbaLogged = 0u;
    uint32_t rxDelbaCount = 0u;
    uint32_t rxSaQueryCount = 0u;
    uint32_t dpReoStReaped = 0u;
    uint16_t allowStaBa = 64u;
    uint16_t staBaForJoin = 0u;
    ReoQdescPool staReoPool = {};
    uint32_t reoStatus[4] = {};
    uint32_t reoErrors[32] = {};
    uint64_t dpRxSw1Ok = 0u;
    uint64_t dpRxExcOk = 0u;
    uint64_t dpRxExcUcast = 0u;
    uint64_t dpRxExcMcast = 0u;
    uint64_t dpRxExcBcast = 0u;
    uint64_t dpRxLinkReturnFail = 0u;
    uint32_t reoStatusLogQuota = 0u;
    struct HttPeerMapEntry {
        bool     inUse;
        uint8_t  vdevId;
        uint16_t peerId;
        uint8_t  mac[6];
    };
    HttPeerMapEntry httPeerMap[16] = {};

    // HTC state
    uint16_t htcCreditCount = 0;
    uint16_t htcCreditSize = 0;
    uint8_t  htcMaxEp = 0;
    uint8_t  wmiEp = 0;
    uint8_t  httEp = 0;
    uint32_t wmiTxCredits = 4u;

    // WMI state
    uint8_t  abiVer[24] = {};
    bool     hasAbiVer = false;
    uint32_t swVer0 = 0, swVer1 = 0, phyCap = 0;
    uint32_t numMemReqs = 0;
    HostMemReq memReqs[16] = {};
    uint32_t numChunks = 0;
    HostMemChunk chunks[16] = {};
    uint32_t hostMemAllocOff = 0;
    uint8_t  macAddr[6] = {0x02, 0x25, 0x15, 0x77, 0x50, 0x01};
    uint32_t activeRequestSeq = 0;
    uint32_t scanIdSeq = 0xa001u;
    uint32_t activeScanId = 0u;
    uint32_t mgmtDescSeq = 1u;
    uint16_t mgmtSeqNum = 1u;
    uint32_t wmiInitStatus = 0xffffffffu;
    int32_t  lastSocWakeRc = -1;
    uint32_t initRetries = 0u;
    uint32_t ceTxFullCnt = 0u;
    uint32_t ceRxTruncDrop = 0u;
    uint32_t wmiCreditStallCnt = 0u;
    uint32_t vdevStopTimeoutCnt = 0u;
    uint32_t peerDelTimeoutCnt = 0u;
    uint32_t scanStopSentCnt = 0u;
    uint32_t nextConnGen = 0u;
    uint32_t activeConnGen = 0u;
    volatile uint32_t queuedConnGen = 0u;
    volatile uint32_t doneConnGen = 0u;
    volatile bool pendAbortScan = false;
    OpdWifiDiagRing diagRing = {};

    // STA state machine
    volatile uint32_t staState = OPD_STA_OFF;
    uint8_t  connBssid[6] = {};
    uint8_t  connSsid[32] = {};
    uint8_t  connSsidLen = 0u;
    uint16_t connFreqMhz = 0u;
    int16_t  connRssiDbm = -50;
    uint16_t connAid = 0u;
    uint16_t connCaps = 0x0431u;
    uint16_t connBeaconInt = 100u;
    bool     connWpa2 = false;
    bool     connEnterprise = false;
    uint8_t  enterprisePmk[32] = {};
    uint32_t enterpriseMskLen = 0u;
    bool     enterpriseMskPending = false; // ioctl thread stored MSK; worker applies it
    bool     enterpriseMskReady = false;  // worker has initialized the EAP 4-way session
    uint32_t enterpriseEarlyKeyDrops = 0u;
    uint32_t enterpriseEapolTxReject = 0u; // userspace EAPOL injection rejected by the narrow TX gate
    uint8_t  connGroupCipher = opd2515_wpa2::kRsnCipherCcmp;
    uint8_t  connAkm = opd2515_wpa2::kRsnAkmPsk;
    bool     connPmf = false;
    bool     connH2e = false;
    bool     connHasAkmPsk = false;
    bool     connHasAppleIe = false;
    bool     connApMfpr = false;
    uint16_t connRsnCap = 0xffffu;
    bool     connHt = true;
    bool     connVht80 = false;
    bool     connHe = false;
    bool     connHe160 = false;
    bool     connHasHeCap = false;
    PeerHeCap connHeCap = {};
    uint32_t connHeOps = 0u;
    uint8_t  connBwMhz = 20u;
    bool     saeEnabled = true;
    bool     heEnabled = true;
    uint32_t txRelHist[16] = {};
    bool     peerCreated = false;
    bool     vdevStarted = false;
    bool     vdevUp = false;
    Wpa2Session wpa2 = {};
    opd2515_sae::SaeSession sae = {};
    volatile uint8_t saeRxState = 0u; // 0=none, 1=anticlog, 2=commitOk, 3=confirmOk, 4=fail
    uint32_t saeConfirmTxLen = 0u;
    uint8_t  saeConfirmTxBuf[64] = {};
    uint64_t stateDeadlineMs = 0u;

    // Async handshake flags updated by WMI event handlers
    volatile bool gotPeerCreateConf = false;
    volatile uint32_t peerCreateStatus = 0xffu;
    volatile bool gotPeerAssocConf = false;
    volatile uint32_t peerAssocStatus = 0xffu;
    volatile bool gotPeerDeleteResp = false;
    volatile bool gotVdevStartResp = false;
    volatile uint32_t vdevStartStatus = 0xffu;
    volatile bool gotVdevStopped = false;
    volatile bool gotAwdlVdevStartResp = false;
    volatile uint32_t awdlVdevStartStatus = 0xffu;
    volatile bool gotAwdlVdevStopped = false;
    volatile bool gotAwdlVdevDeleteResp = false;
    volatile bool gotAwdlPeerCreateConf = false;
    volatile uint32_t awdlPeerCreateStatus = 0xffu;
    volatile bool gotAwdlPeerAssocConf = false;
    volatile uint32_t awdlPeerAssocStatus = 0xffu;
    volatile bool gotAwdlPeerDeleteResp = false;
    volatile bool gotInstallKeyComp = false;
    volatile uint32_t installKeyStatus = 0xffu;
    volatile bool gotAuthResp = false;
    volatile uint16_t authRespStatus = 0xffffu;
    volatile bool gotAssocResp = false;
    volatile uint16_t assocRespStatus = 0xffffu;
    volatile uint16_t assocRespAid = 0u;

    // Queued requests from macOS WifiNet or serial commands
    PendingScanReq    pendScan = {};
    PendingConnectReq pendConn = {};
    volatile bool     pendDisconnect = false;
    LinkCheck         linkCheck;
    StaTraffic        staTraffic;
    GroupKeyRetry     groupKeys;
    GroupFrameWatch   groupWatch;
    // The AP's group-addressed frames on en0 since boot: decrypted, not decrypted; frames the hardware could not decrypt that
    // are not the AP's group frames, and those without an 802.11 header to tell; decrypted frames with a group destination
    // that the AP sent to us alone (address 1 not a group address, under the pairwise key); the key index of the last not
    // decrypted.
    uint32_t          grpRead = 0u, grpMissed = 0u, grpOther = 0u, grpNotRaw = 0u, grpToUs = 0u;
    uint8_t           grpMissedKey = 0u;
    QuietWatch        quietWatch;
    // kern.opd2515.wifi_auto_rejoin, on from boot, `s6 wifi link auto on`: the firmware asks an AP that disowns the station, see
    // wifiQuietTick(), and a lost group key ends the connection, see wifiGroupFrameTick()
    volatile bool     saQueryOn = true;
    bool              saQuerySent = false; // the command for it went out on this connection
    uint64_t          saQueryNextMs = 0u;  // not sent again before this, after a send that failed
    uint32_t          quietCount = 0u;     // silences found
    uint32_t          saQueryLost = 0u;    // connections ended because the AP did not answer the firmware
    volatile uint32_t pendLinkTest = 0u;  // `s6 wifi link`: 1 = ask the AP, 2 = ask an address that no AP has
    bool              linkTestGone = false;
    volatile bool     dbglogEnabled = true;
    volatile bool     diagAutoDisable = false;
    volatile bool     pendDbglogOff = false;
    volatile bool     staPsEnabled = false;
    volatile bool     staPsAutoEnable = true;
    volatile uint8_t  pendStaPsOp = 0u; // 0=none, 1=off, 2=on (serialized on wifiWorkerLoop)
    uint32_t          connScanLogCnt = 0u;
    volatile uint32_t scanDoneSeq = 0u;
    volatile uint32_t connDoneSeq = 0u;
    volatile int32_t  lastConnResult = OPD_WIFI_RES_FAIL;

    // AWDL S1 runtime state (vdev 1 = IBSS, strictly OFF by default at boot!)
    enum AwdlCmdOp : uint32_t {
        kAwdlOpNone  = 0u,
        kAwdlOpStart = 1u,
        kAwdlOpStop  = 2u,
        kAwdlOpChan  = 3u,
        kAwdlOpPsf   = 4u,
        kAwdlOpRoc   = 5u,
        kAwdlOpTsf   = 6u,
        kAwdlOpMif   = 7u,
        kAwdlOpReoq  = 8u,
    };
    volatile uint32_t pendAwdlOp = kAwdlOpNone;
    uint32_t          pendAwdlArg0 = 0u;
    uint32_t          pendAwdlArg1 = 0u;
    volatile uint32_t awdlCmdDoneSeq = 0u;
    volatile bool     awdlEnabled = false;
    bool              awdlVdevCreated = false;
    bool              awdlBssPeerCreated = false;
    bool              awdlVdevStarted = false;
    bool              awdlVdevUp = false;
    bool              awdlRingHeld = false; // no AWDL frame may go on the TCL ring; written with txLock held, see wifiAwdlHoldRing()
    bool              awdlVht80 = false;
    uint32_t          awdlFreqMhz = 5745u;
    uint8_t           awdlMac[6] = {};
    uint8_t           awdlVdevMac[6] = {};
    uint8_t           pendAwdlMac[6] = {};
    bool              pendAwdlMacChange = false;
    uint8_t           awdlLastAlignedSlot = 0xffu;
    uint32_t          awdlDeferEnq = 0u;
    uint32_t          awdlDeferFlush = 0u;
    uint32_t          awdlDeferTimeout = 0u;
    uint32_t          awdlDeferDropFull = 0u;
    uint64_t          awdlLastPsfTxMs = 0u;
    uint64_t          awdlLastTsfCalMs = 0u;
    uint64_t          awdlLastExpireMs = 0u;
    opd2515_awdl::AwdlMgmtCompletions awdlMgmt = {};
    uint32_t          awdlRecoverCount = 0u;
    opd2515_awdl::AwdlRestarts awdlRestarts = {}; // worker thread
    uint32_t          awdlBadLlcLogged = 0u;
    uint32_t          awdlActionRxOther = 0u;
    uint32_t          awdlOtherActLogged = 0u;
    uint32_t          awdlScanSkipped = 0u;
    uint64_t          awdlLastDataMs = 0u;
    uint64_t          en0LastDataMs  = 0u;
    uint32_t          dpRxReoDupDrop = 0u;
    uint32_t          awdlActionRxWhileOff = 0u;
    uint32_t          awdlRxLogged = 0u;
    const opd_awdl_driver_events *awdlEvents = nullptr;
    uint32_t          awdlOperMode = 0u;
    uint32_t          awdlDataTxMode = 0u; // see awdlSelectDataTxOffchan()
    uint32_t          awdlOffchanSeq = 1u;
    bool              awdlOffSlotBusy[kAwdlOffchanBufCount] = {};
    uint32_t          awdlOffSlotDescId[kAwdlOffchanBufCount] = {};
    uint64_t          awdlOffSlotSentMs[kAwdlOffchanBufCount] = {};
    uint8_t           awdlOffSlotLong[kAwdlOffchanBufCount] = {}; // long buffer of the slot's frame, counted from 1; 0: none
    uint32_t          awdlOffCompOk = 0u;
    uint32_t          awdlOffCompErr = 0u;
    uint32_t          awdlOffTxDropFull = 0u;
    uint32_t          awdlOffLastErr = 0u;       // status of the last WMI_OFFCHAN_DATA_TX that failed
    uint32_t          awdlTxWhileDown = 0u;      // frames refused because the interface was down
    uint32_t          awdlVdevStopTimeouts = 0u; // VDEV_STOP without an answer
    opd2515_awdl::AwdlVdevFlag awdlNoCabq = {};  // kVdevParamDisableCabq; `want` is the console's, `told` the worker's
    uint32_t          awdlTclCompOk = 0u;
    uint32_t          awdlTclCompErr = 0u;
    uint64_t          awdlTclArrivedMs = 0u; // last unicast frame a device acknowledged on the ring, without those of AwdlUniQueue; written with txLock held
    uint64_t          awdlLastMifTxMs = 0u;
    uint32_t          awdlRawRxLogged = 0u;
    uint32_t          awdlTsfLogCount = 0u;
    enum : uint8_t { kAwdlHeardAny = 1u, kAwdlHeardNear = 2u };
    uint8_t           awdlHeard = 0u; // devices heard on the AWDL channel since the last MIF, see awdlShouldSendMif()
    bool              awdlIdleMif = false; // `s6 wifi awdl idlemif`
    uint64_t          awdlLastStateNotifyMs = 0u;
    uint16_t          awdlChanSeqFreqs[16] = {};
    uint8_t           awdlChanSeqCount = 0u;
    // Parking vdev 1 on the station's channel while AWDL is idle (see AwdlPark); worker thread unless noted.
    // A sequence set with APPLE80211_IOC_AWDL_SYNC_CHANNEL_SEQUENCE, channel numbers; protected by `lock`. wifip2pd on macOS 27
    // only reads the sequence, so it stays unset unless another client sets one.
    uint8_t           awdlWantSeq[16] = {};
    bool              awdlWantSeqSet = false;    // protected by `lock`
    volatile uint32_t awdlTrafficActive = 0u;    // peer traffic entries that need AWDL, from Opd2515WifiAwdl.cpp
    uint32_t          awdlVdevMhz = 0u;          // where vdev 1 runs: awdlFreqMhz, or the station's channel while parked
    opd2515_awdl::AwdlPark awdlPark = {};
    opd2515_awdl::AwdlParkVisits awdlVisit = {};
    uint8_t           awdlParkAdvert[16] = {};   // the sequence PSF and MIF announce while parked
    uint32_t          awdlParkMaxVisits = 3u;    // `s6 wifi awdl park visits`
    uint64_t          awdlParkMaskMs = 0u;       // when the visited slots were last chosen
    volatile uint32_t awdlVisitSid = 0u;         // scan id of the visit in flight, 0 for none; the event handler clears it
    volatile bool     awdlVisitOnChan = false;   // the firmware reported it on the AWDL channel; the worker sends PSF and MIF
    bool              awdlVisitSent = false;     // PSF and MIF of the visit in flight went out
    uint64_t          awdlVisitStartMs = 0u;
    uint64_t          awdlVisitEndMs = 0u;       // a visit without an end report is given up after this
    uint32_t          awdlVisits = 0u, awdlVisitFails = 0u, awdlVisitLost = 0u, awdlVisitOnChanEvts = 0u, awdlVisitBlindTx = 0u;
    uint64_t          awdlLastSearchMs = 0u;     // the last visit that looked for the master, see kAwdlSearchMs
    uint32_t          awdlParkBwMhz = 0u;        // width of vdev 1 while parked
    uint32_t          awdlParkQuotaMark = 0u;    // awdlQuotaEvts when vdev 1 was last parked
    uint32_t          awdlVisitSearches = 0u;
    uint8_t           awdlChanSeqIdx = 0u;
    uint8_t           awdlSvcTlvs[1536] = {}; // SHENG_AWDL_MIF_SVC_TLVS_MAX
    uint16_t          awdlSvcTlvsLen = 0u;
    uint8_t           awdlSvcTlvsSnap[1536] = {};
    uint32_t          awdlKickoutCount = 0u;
    opd2515_awdl::AwdlHwSlot awdlHwPeers[kAwdlHwMaxPeers] = {};
    uint32_t          awdlHwDeleting = kAwdlHwMaxPeers; // slot whose PEER_DELETE is being waited for
    uint32_t          awdlHwEvicts = 0u;
    uint32_t          awdlHwRejects = 0u;
    uint32_t          awdlHwDelTimeouts = 0u;
    uint32_t          awdlRcResets = 0u;         // peers given up for awdlShouldResetPeerRateCtrl()
    uint32_t          awdlDeferLate = 0u;        // `txmode 4`: frames whose device did not come within kSequenceMs
    uint32_t          awdlDeferMoved = 0u;       // and those that went to AwdlUniQueue because it had no firmware peer
    opd2515_awdl::AwdlPathTally awdlQueuePaths = {}; // protected by `lock`
    opd2515_awdl::AwdlTclPeerFailCand awdlRcCand[opd2515_awdl::AwdlTclPeerFailTracker::kMaxTracked] = {}; // worker thread
    opd2515_awdl::AwdlNarrow awdlNarrow = {};    // worker thread; the console only calls set()
    bool              widthNotify = false;       // the firmware has kWmiServiceWidthNotify
    bool              joinOnly20 = false;        // the next associations on 5 GHz ask for 20 MHz
    bool              connOnly20 = false;        // the current one does; worker thread
    bool              only20Unproven = false;    // one that does was started and has not come up; worker thread
    uint32_t          awdlHwRebuilds = 0u;    // see wifiAwdlRebuildKicked()
    uint64_t          awdlLastRebuildMs = 0u;
    uint32_t          awdlRebuildLongMs = 0u; // the longest one
    uint32_t          awdlStartCount = 0u;
    uint32_t          awdlRingStopsLogged = 0u;
    uint64_t          awdlLastHwScanMs = 0u;
    // Queued requests from Opd2515WifiAwdl.cpp (protected by gWifi.lock)
    bool              pendAwdlCfg = false;
    int               pendAwdlCfgEn = 0;
    uint32_t          pendAwdlCfgMode = 0u;
    uint8_t           pendAwdlCfgMac[6] = {};
    bool              pendAwdlCfgHasMac = false;
    volatile bool     pendAwdlSleep = false;
    struct PendingAwdlActionTx {
        bool     used;
        uint8_t  dst[6];
        uint32_t freq;
        uint16_t len;
        uint8_t  body[1600];
    };
    PendingAwdlActionTx pendAwdlActTx[4] = {};
    struct PendingAwdlPeerReq {
        bool    used;
        uint8_t mac[6];
    };
    PendingAwdlPeerReq pendAwdlPeerReq[4] = {};
    static constexpr uint32_t kAwdlOffTxQSize = 32u;
    struct PendingAwdlOffchanTx {
        uint16_t len;
        uint8_t  frame[1600];
    };
    PendingAwdlOffchanTx pendAwdlOffTx[kAwdlOffTxQSize] = {};
    uint32_t          awdlOffTxHead = 0u;
    uint32_t          awdlOffTxTail = 0u;
    uint32_t          awdlOffTxCount = 0u;
    struct PendingAwdlDeferTx {
        uint16_t len;
        uint8_t  frame[1600];
    };
    PendingAwdlDeferTx awdlDeferQ[opd2515_awdl::AwdlDeferList::kCap] = {};
    opd2515_awdl::AwdlDeferList awdlDefer = {}; // the buffers of awdlDeferQ in use
    opd2515_awdl::AwdlUniQueue        awdlUni = {}; // protected by gWifi.lock; owns buffers of kAwdlRawBufBytes
    uint32_t          awdlUniRate = opd2515_awdl::kAwdlUniOfdmMbps; // of a first try with 0x7009, unless AwdlUniRate lowers it; see offchanRateCode()
    bool              awdlTxAuto = true; // AwdlAutoRate chooses for full frames; `txrate` and `tune off*` end that
    opd2515_awdl::AwdlRxMeter         awdlRxMeter = {}; // worker thread, like the next one
    RxFormatMeter                     awdlRxFormat = {}, en0RxFormat = {};
    opd2515_awdl::AwdlMifStore        awdlMifs = {};
    opd2515_awdl::AwdlCaps            awdlCaps = {}; // for the next MIF
    uint32_t                          awdlAddbaTid[16] = {}; // ADDBA requests to awdl0
    opd2515_awdl::AwdlAddbaResponses  awdlAddba = {};
    WmiResmgrQuota    awdlQuotaEvt = {}; // how the firmware divides the time between the two channels, from its last report
    uint32_t          awdlQuotaEvts = 0u;
    opd2515_awdl::AwdlEngineState     awdl = {};
    opd2515_awdl::ParsedAwdlAction    awdlParsedTmp = {};
    opd2515_awdl::AwdlBuildActionParams awdlBuildTmp = {};
    opd_awdl_status   awdlStatusTmp = {};
    uint8_t           awdlTxFrameBuf[2048] = {};
    uint8_t           awdlTxRawBuf[1600] = {};
    uint8_t           awdlUniBuf[opd2515_awdl::kAwdlUniScratch] = {};
    uint8_t           awdlRxEthBuf[1600] = {};
    uint8_t           awdlCmdScratch[0xc0] = {};

    // Scan cache (256 APs in BSS, heap-allocated via IOMallocData to keep kernel __DATA compact)
    Opd2515WifiBss *aps = nullptr;
    uint32_t  numAps = 0u;
    uint32_t  mgmtRxCount = 0u;
    uint32_t  mgmtDropShort = 0u;
    uint32_t  mgmtDropCrc = 0u;
    uint32_t  mgmtDropNoTlv = 0u;
    uint32_t  mgmtDropOther = 0u;
    uint32_t  mgmtOffChanBleed = 0u;
    uint32_t  scanEventCount = 0u;
    uint32_t  htcShortRxCount = 0u;
    uint32_t  htcEp0RxCount = 0u;
    uint32_t  htcOtherEpRxCount = 0u;
    uint32_t  htcBundleRxCount = 0u;
    uint32_t  wmiUnknownEvtCount = 0u;
    uint32_t  wmiDiagEvtCount = 0u; // the firmware's log messages among them
    struct UnkWmiEvt {
        uint32_t evtId;
        uint32_t count;
        uint32_t lastLen;
        uint32_t w0;
        uint32_t w1;
        uint32_t w2;
    };
    UnkWmiEvt unkEvts[12] = {};
    uint32_t  numUnkEvts = 0u;
    opd2515_a80211::ScanCoverage scanCoverage = {};
    opd2515_a80211::ScanCacheRefresh scanRefresh = {};
    volatile bool scanActive = false;
    uint64_t  scanDeadlineMs = 0u;

    // Callbacks into Opd2515WifiNet.cpp
    Opd2515WifiNetCallbacks cb = {};

    // BSS scratch buffers (keep ALL function stack frames <= 512 B!)
    uint8_t   htcTxBuf[3520]  = {};
    uint8_t   htcRxRaw[3520]  = {};
    uint8_t   httRxRaw[2048]  = {};
    uint8_t   htcCtrlBuf[512] = {};
    uint8_t   wmiTxBuf[3520]  = {};
    uint8_t   wmiEvtBuf[3520] = {};
    uint8_t   wmiTlvBuf[2048] = {};
    uint8_t   scanCmdBuf[1024] = {};
    uint8_t   mgmtFrameBuf[384] = {};
    uint8_t   eapolReplyBuf[256] = {};
    uint8_t   eapolScratch[512] = {};
    Opd2515WifiBss sortTmpBss = {};
    PendingConnectReq activeConnReq = {};
    PendingScanReq    activeScanReq = {};
};

WifiCtrlState gWifi;

// Leaf lock only. Never hold across callbacks, formatting or hardware access.
IOSimpleLock *gFaultLock;
OpdWifiRecorder gFault;
uint64_t gLastRxMs, gLastTxMs;

OpdFaultMark faultMark(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return {wifiNowMs(), gWifi.awdlLastDataMs, 0, a, b, c, d, gWifi.connFreqMhz,
            gWifi.awdlFreqMhz, gWifi.awdlVdevUp, __atomic_load_n(&gWifi.staPsEnabled, __ATOMIC_RELAXED)};
}

void faultTraffic() {
    gFault.live.rxMs = __atomic_load_n(&gLastRxMs, __ATOMIC_RELAXED);
    gFault.live.txMs = __atomic_load_n(&gLastTxMs, __ATOMIC_RELAXED);
}

} // namespace

extern "C" void opd_wifi_fault_init(void) {
    if (!gFaultLock) gFaultLock = IOSimpleLockAlloc();
}

extern "C" void opd_wifi_fault_note(OpdFaultEvent ev, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (!gFaultLock) return;
    IOSimpleLockLock(gFaultLock);
    if (!gFault.active) faultTraffic();
    gFault.note(ev, faultMark(a, b, c, d));
    IOSimpleLockUnlock(gFaultLock);
}

extern "C" __attribute__((noinline))
int opd_wifi_format_fault(char *buf, uint32_t cap) {
    static const char *const names[] = {
        "REQUEST", "CACHE_HIT", "COALESCED", "JOIN_GUARD", "FRESH_LINK_GUARD",
        "COVERAGE_HIT", "AWDL_DATA_GUARD", "WMI_SUBMIT", "WMI_STARTED",
        "FOREIGN_CHANNEL", "HOME_CHANNEL", "COMPLETED", "ABORTED", "START_FAILED",
        "TIMEOUT", "ADDBA", "REO", "WMI_REO", "MGMT", "ADDBA_DONE",
        "SLAVE", "WLAN", "FAULT", "FATAL", "RESET", "LINK_LOST", "RESTART", "QMI", "QMI_DONE",
        "QMI_FAILED", "WMI_READY", "DP_READY", "GET_POWER", "GET_OFF", "SET_POWER",
        "DISCONNECT", "AVAILABLE_OPEN", "AVAILABLE_READY", "POWER_CHANGED", "ASSOC_REQUEST",
        "ASSOC_DONE", "RESULT"
    };
    static_assert(sizeof(names) / sizeof(names[0]) == WF_COUNT, "fault labels");
    if (!buf || !cap) return EINVAL;
    buf[0] = 0;
    if (!gFaultLock) return ENXIO;
    auto *snapshot = static_cast<OpdWifiFault *>(IOMallocData(sizeof(OpdWifiFault)));
    if (!snapshot) return ENOMEM;
    IOSimpleLockLock(gFaultLock);
    *snapshot = gFault.saved.epoch ? gFault.saved : gFault.live;
    const bool active = gFault.active;
    IOSimpleLockUnlock(gFaultLock);

    const auto &snap = *snapshot;
    const auto &r = snap.ring;
    static const char *const kinds[] = {"none", "CE_TX", "CE_RX", "REO", "WBM", "TCL", "MGMT"};
    static const char *const sources[] = {"none", "BAR", "DMA", "SW"};
    static const char *const failures[] = {"none", "all_ones", "range", "alignment", "geometry"};
    uint64_t done = snap.marks[WF_COMPLETED].ms;
    int n = snprintf(buf, cap,
        "v=1 epoch=%u active=%u fault_ms=%llu ring_ms=%llu rings=%u kind=%s index=%u source=%s failure=%s "
        "dma=%x bar=%x sw=%x words=%u stride=%u last_rx_ms=%llu last_tx_ms=%llu scan_age_ms=%lld\n"
        "event order ms a b c d sta_mhz awdl_mhz awdl_up ps awdl_data_ms\n",
        snap.epoch, active, snap.ms, snap.ringMs, snap.rings,
        opd_fault_label(kinds, sizeof(kinds) / sizeof(kinds[0]), r.kind), r.index,
        opd_fault_label(sources, sizeof(sources) / sizeof(sources[0]), r.source),
        opd_fault_label(failures, sizeof(failures) / sizeof(failures[0]), r.failure),
        r.dma, r.reg, r.sw, r.words, r.stride, snap.rxMs, snap.txMs,
        done && snap.ms >= done ? (long long)(snap.ms - done) : -1LL);
    uint32_t pos = opd_fault_advance(0, cap, n);
    for (unsigned i = 0; i < WF_COUNT && n > 0 && pos < cap - 1u; ++i) {
        const auto &m = snap.marks[i];
        if (!m.order) continue;
        n = snprintf(buf + pos, cap - pos, "%s %u %llu %u %u %u %u %u %u %u %u %llu\n",
                     names[i], m.order, m.ms, m.a, m.b, m.c, m.d, m.staMhz, m.awdlMhz,
                     m.awdlUp, m.ps, m.awdlDataMs);
        pos = opd_fault_advance(pos, cap, n);
    }
    buf[pos] = 0;
    IOFreeData(snapshot, sizeof(OpdWifiFault));
    return n > 0 ? 0 : EIO;
}

namespace {

bool gRingFault = false;
bool gRecovering = false;

bool recovering() {
    return __atomic_load_n(&gRecovering, __ATOMIC_ACQUIRE);
}

bool ringFaulted() {
    return __atomic_load_n(&gRingFault, __ATOMIC_ACQUIRE);
}

// Host access to the Wi-Fi chip is paused so that its processor may sleep (opd2515_wifi_chip_sleep).
constexpr uint32_t kWifiRun     = 0u;
constexpr uint32_t kWifiParkReq = 1u; // the worker thread is asked to stop at the top of its loop
constexpr uint32_t kWifiParked  = 2u; // the worker thread stopped: nothing polls the rings
constexpr uint32_t kWifiResume  = 3u; // the chip is awake again: the worker thread tells the firmware and goes on
constexpr uint32_t kWifiParkWaitMs = 17000u; // longer than wifiWowEnter() takes
constexpr uint32_t kWifiParkAgainMs = 10000u; // the same with kWowAgain
constexpr uint32_t kWifiAwdlStopMs = 2700u;  // wifiAwdlDoStop(): 200 ms for each of 8 peers, then three waits of 900 ms in all
static_assert(wowLongestMs(kWowFirst) + kWifiAwdlStopMs < kWifiParkWaitMs && wowLongestMs(kWowAgain) + kWifiAwdlStopMs < kWifiParkAgainMs,
              "the worker thread answers before the sleeping thread gives up");
volatile uint32_t gWifiPark   = kWifiRun;
volatile int32_t  gWifiWowRc  = 0;     // result of the last wifiWowEnter()
volatile uint32_t gWifiWowAck = 0u;    // last HTC suspend answer (kHtcMsgSuspend*), 0 = none yet
volatile uint32_t gWifiWowRaw = 0u;    // that answer's first word
volatile bool     gWifiWowRetry = false; // the request repeats one that failed earlier in the same sleep
bool              gWifiWowLog = false; // wifiWowEnter() opened the firmware's log
uint32_t          gWifiWowLogMs = 0u; // and waited this long for a message
volatile uint32_t gWifiWowUp  = 0u;    // WMI_WOW_WAKEUP_HOST events seen
bool              gWifiWowAwdl = false; // AWDL ran before the firmware was suspended
constexpr uint32_t kWowBlockTx    = 1u;  // hold back outgoing data frames
constexpr uint32_t kWowWakeEvents = 2u;  // tell the firmware which events may wake it
constexpr uint32_t kWowDataFilter = 4u;  // drop broadcast other than ARP, unless a magic packet may wake the host
constexpr uint32_t kWowNoPause    = 8u;  // WOW_IFACE_PAUSE_DISABLED
constexpr uint32_t kWowKeepAwdl   = 16u; // leave AWDL running
constexpr uint32_t kWowIdlePs     = 32u; // idle power save while suspended
constexpr uint32_t kWowMagic      = 64u; // a magic packet wakes the host
uint32_t          gWifiWowCfg   = kWowBlockTx | kWowWakeEvents | kWowDataFilter | kWowIdlePs;
uint32_t          gWifiWowFlags = 0u;   // flags word of WMI_WOW_ENABLE
uint32_t          gWifiWowDtim  = 0u;   // the last opd2515_wifi_sleep_dtim sent to the firmware
uint32_t          gWifiWowTries = 0u;   // requests sent by the last wifiWowEnter()
volatile uint32_t gWifiSleepPath = 0u;  // ChipSleepPath of the sleep asked for or under way
volatile uint32_t gWifiResumeUp = 0u;   // WMI_PDEV_RESUME events seen
bool              gWifiSuspendSent = false; // wifiSuspendEnter() sent WMI_PDEV_SUSPEND

__attribute__((noinline))
void reportRingFault(OpdRingKind kind, uint32_t index, RingSource src,
                     uint32_t dma, uint32_t reg, uint32_t sw, uint32_t words, uint32_t stride) {
    if (gFaultLock) {
        uint32_t raw = src == RingBar ? reg : src == RingDma ? dma : sw;
        IOSimpleLockLock(gFaultLock);
        if (!gFault.active) faultTraffic();
        const auto m = faultMark(kind, index, src, raw);
        gFault.invalid(m.ms, {kind, index, src, ringFailure(raw, words, stride), dma, reg, sw, words, stride});
        if (gFault.saved.rings == 1) gFault.note(WF_FAULT, m);
        IOSimpleLockUnlock(gFaultLock);
    }
    __atomic_store_n(&gRingFault, true, __ATOMIC_RELEASE);
}

// The worker still polls for the firmware reply during a park request.
// It stops before the chip sleeps and resumes polling after the wake completes.
bool ringPollingAllowed() {
    const uint32_t park = __atomic_load_n(&gWifiPark, __ATOMIC_ACQUIRE);
    return (park == kWifiRun || park == kWifiParkReq) && !ringFaulted();
}

uint32_t destinationHead(SrngRing &r) {
    if (!ringPollingAllowed()) return r.tp;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    const RingLook l = r.head.look(*r.hwPtrVa, r.tp, r.ringSizeWords, r.esz, wifiNowMs(), [&r] { return barRd32(gWifi.barVa, r.r2); });
    if (l.src != RingValid) {
        const OpdRingKind kind = r.ringId >= 128 ? WF_WBM : r.ringId >= 100 ? WF_CE_RX : WF_REO_RING;
        reportRingFault(kind, kind == WF_CE_RX ? r.pipe : r.ringId, l.src, l.dma, l.reg, r.tp, r.ringSizeWords, r.esz);
    }
    return l.head;
}

uint32_t shownHead(const SrngRing &r) {   // for a status line: changes nothing
    if (!r.hwPtrVa || !ringPollingAllowed()) return r.tp;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    return *r.hwPtrVa;
}

bool validTxTail(const SrngRing &r, uint32_t dma, bool hasBar = false, uint32_t reg = 0) {
    RingSource src = !validRingOffset(dma, r.ringSizeWords, r.esz) ? RingDma :
        hasBar && !validRingOffset(reg, r.ringSizeWords, r.esz) ? RingBar : RingValid;
    if (src != RingValid) {
        reportRingFault(r.ringId == 24 ? WF_TCL : WF_CE_TX, r.pipe, src, dma, reg, r.hp, r.ringSizeWords, r.esz);
    }
    return !ringFaulted();
}

void wifiEnsureLocks() {
    if (!gWifi.lock) gWifi.lock = IOLockAlloc();
    if (!gWifi.txLock) gWifi.txLock = IOLockAlloc();
    if (gWifi.lock && !__atomic_load_n(&gWifi.aps, __ATOMIC_ACQUIRE)) {
        IOLockLock(gWifi.lock);
        if (!gWifi.aps) {
            constexpr size_t kBytes =
                static_cast<size_t>(opd2515_a80211::kBssCacheMax) * sizeof(Opd2515WifiBss);
            auto *buf = static_cast<Opd2515WifiBss *>(IOMallocData(kBytes));
            if (buf) {
                memset(buf, 0, kBytes);
                __atomic_store_n(&gWifi.aps, buf, __ATOMIC_RELEASE);
            }
        }
        IOLockUnlock(gWifi.lock);
    }
}

// ---- BAR mapping ----
bool wifiEnsureBar() {
    if (!opd2515_wifi_get_hw(&gWifi.hw)) {
        sm8845_usbcon_printf("[wifi] HW info unavailable (run `s6 wifi mission` first)\r\n");
        return false;
    }
    if (!gWifi.hw.inMission || !gWifi.hw.barPhys || gWifi.hw.barSize < 0x180000u) {
        sm8845_usbcon_printf("[wifi] REFUSED: inMission=%u bar=0x%llx sz=0x%x\r\n",
                             gWifi.hw.inMission ? 1u : 0u,
                             (unsigned long long)gWifi.hw.barPhys, gWifi.hw.barSize);
        return false;
    }
    if (!gWifi.hw.dmaVa || gWifi.hw.dmaSize < (kOffDpTxBufs + kDpTxCount * kDpBufStride)) {
        sm8845_usbcon_printf("[wifi] REFUSED: CB78 DMA pool too small (0x%x < 0x%x)\r\n",
                             gWifi.hw.dmaSize, kOffDpTxBufs + kDpTxCount * kDpBufStride);
        return false;
    }
    if (!gWifi.barVa) {
        IODeviceMemory *mem = IODeviceMemory::withRange(gWifi.hw.barPhys, gWifi.hw.barSize);
        if (!mem) return false;
        gWifi.barMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        if (!gWifi.barMap) return false;
        gWifi.barVa = reinterpret_cast<volatile uint8_t *>(gWifi.barMap->getVirtualAddress());
    }
    return gWifi.barVa != nullptr;
}

// ---- Generic SRNG helpers (used by both CE and DP rings) ----
void srngWriteDoorbell(const SrngRing &r, uint32_t wordIdx) {
    if (ringFaulted()) return;
    uint32_t r2Off = r.isDst ? (r.r2 + 4u) : r.r2;
    if (gWifi.dbMode == kDbDirect || gWifi.dbMode == kDbBoth) {
        barWr32(gWifi.barVa, r2Off, wordIdx);
    }
    if ((gWifi.dbMode == kDbShadow || gWifi.dbMode == kDbBoth) && r.shadowIdx < 40u) {
        barWr32(gWifi.barVa, kShadowBaseOff + r.shadowIdx * 4u, wordIdx);
    }
}

void srngProgramSrc(SrngRing &r, uint32_t miscEnableVal = 0x42u) {
    uint32_t misc = barRd32(gWifi.barVa, r.r0 + 0x10u);
    barWr32(gWifi.barVa, r.r0 + 0x10u, misc & ~0x40u);
    barWr32(gWifi.barVa, r.r0 + 0x00u, static_cast<uint32_t>(r.ringIova));
    barWr32(gWifi.barVa, r.r0 + 0x04u,
            static_cast<uint32_t>(r.ringIova >> 32) | ((r.ringSizeWords & 0xfffffu) << 8));
    barWr32(gWifi.barVa, r.r0 + 0x08u, r.esz);
    // Verified from hal_srng_src_hw_init_generic @ 0x42fb18:
    //   ring_id == 0x78 (120 = HAL_WBM_IDLE_LINK) skips TP_ADDR (R0+0x1c/+0x20) and uses MISC = 0x43!
    if (r.ringId != 120u) {
        barWr32(gWifi.barVa, r.r0 + 0x1cu, static_cast<uint32_t>(r.hwPtrIova));
        barWr32(gWifi.barVa, r.r0 + 0x20u, static_cast<uint32_t>(r.hwPtrIova >> 32));
    }
    barWr32(gWifi.barVa, r.r0 + 0x30u, 0u);
    barWr32(gWifi.barVa, r.r0 + 0x34u, 0u);
    barWr32(gWifi.barVa, r.r0 + 0x48u, kMsiIovaAddr);
    barWr32(gWifi.barVa, r.r0 + 0x4cu, 0u);
    barWr32(gWifi.barVa, r.r0 + 0x50u, 0u);
    *r.hwPtrVa = 0u;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    barWr32(gWifi.barVa, r.r2 + 0x00u, 0u);
    barWr32(gWifi.barVa, r.r2 + 0x04u, 0u);
    r.hp = 0u;
    r.tp = 0u;
    barWr32(gWifi.barVa, r.r0 + 0x10u, miscEnableVal);
}

void srngProgramDst(SrngRing &r) {
    uint32_t misc = barRd32(gWifi.barVa, r.r0 + 0x10u);
    barWr32(gWifi.barVa, r.r0 + 0x10u, misc & ~0x40u);
    barWr32(gWifi.barVa, r.r0 + 0x00u, static_cast<uint32_t>(r.ringIova));
    barWr32(gWifi.barVa, r.r0 + 0x04u,
            static_cast<uint32_t>(r.ringIova >> 32) | ((r.ringSizeWords & 0xfffffu) << 8));
    barWr32(gWifi.barVa, r.r0 + 0x08u, ((r.ringId & 0xffu) << 8) | (r.esz & 0xffu));
    barWr32(gWifi.barVa, r.r0 + 0x14u, static_cast<uint32_t>(r.hwPtrIova));
    barWr32(gWifi.barVa, r.r0 + 0x18u, static_cast<uint32_t>(r.hwPtrIova >> 32));
    barWr32(gWifi.barVa, r.r0 + 0x24u, 0u);
    barWr32(gWifi.barVa, r.r0 + 0x48u, kMsiIovaAddr);
    barWr32(gWifi.barVa, r.r0 + 0x4cu, 0u);
    barWr32(gWifi.barVa, r.r0 + 0x50u, 0u);
    *r.hwPtrVa = 0u;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    barWr32(gWifi.barVa, r.r2 + 0x00u, 0u);
    barWr32(gWifi.barVa, r.r2 + 0x04u, 0u);
    r.hp = 0u;
    r.tp = 0u;
    barWr32(gWifi.barVa, r.r0 + 0x10u, 0x40u);
}

// ---- CE Pipe setup & I/O ----
void ceSetupTxPipe(CeTxPipe &tx, uint32_t pipe, uint32_t nent, uint32_t ringSlot,
                   uint32_t shadowIdx, uint32_t bufOff, uint32_t bufStride, uint32_t maxPkt) {
    memset(&tx, 0, sizeof(tx));
    tx.src.pipe          = pipe;
    tx.src.isDst         = false;
    tx.src.r0            = ceSrcR0(pipe);
    tx.src.r2            = ceSrcR2(pipe);
    tx.src.shadowIdx     = shadowIdx;
    tx.src.nent          = nent;
    tx.src.esz           = 4u;
    tx.src.ringSizeWords = nent * 4u;
    tx.src.ringVa        = gWifi.hw.dmaVa + kOffCeRingsBase + ringSlot * 0x1000u;
    tx.src.ringIova      = gWifi.hw.dmaIova + kOffCeRingsBase + ringSlot * 0x1000u;
    tx.src.hwPtrVa       = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffCePtrShadow + ringSlot * 64u);
    tx.src.hwPtrIova     = gWifi.hw.dmaIova + kOffCePtrShadow + ringSlot * 64u;
    tx.bufVa             = gWifi.hw.dmaVa + bufOff;
    tx.bufIova           = gWifi.hw.dmaIova + bufOff;
    tx.bufStride         = bufStride;
    tx.maxPkt            = maxPkt;
    memset(tx.src.ringVa, 0, nent * 16u);
    wifiCleanInvDcache(tx.src.ringVa, nent * 16u);
    srngProgramSrc(tx.src);
}

void ceRxReplenishOne(CeRxPipe &rx) {
    uint32_t idx = rx.swPostIdx;
    uint64_t iova = rx.bufIova + static_cast<uint64_t>(idx) * rx.bufStride;
    uint8_t *va   = rx.bufVa   + static_cast<uint64_t>(idx) * rx.bufStride;
    wifiCleanInvDcache(va, rx.maxPkt);

    uint32_t *desc = reinterpret_cast<uint32_t *>(rx.dst.ringVa) + rx.dst.hp;
    encodeCeDstDesc(desc, iova);
    wifiCleanInvDcache(desc, 8u);

    rx.dst.hp = (rx.dst.hp + rx.dst.esz) % rx.dst.ringSizeWords;
    rx.swPostIdx = (idx + 1u) & (rx.dst.nent - 1u);
}

void ceSetupRxPipe(CeRxPipe &rx, uint32_t pipe, uint32_t nent, uint32_t dstSlot, uint32_t stSlot,
                   uint32_t dstShadowIdx, uint32_t stShadowIdx,
                   uint32_t bufOff, uint32_t bufStride, uint32_t maxPkt) {
    memset(&rx, 0, sizeof(rx));
    rx.dst.pipe          = pipe;
    rx.dst.isDst         = false;
    rx.dst.r0            = ceDstR0(pipe);
    rx.dst.r2            = ceDstR2(pipe);
    rx.dst.shadowIdx     = dstShadowIdx;
    rx.dst.nent          = nent;
    rx.dst.esz           = 2u;
    rx.dst.ringSizeWords = nent * 2u;
    rx.dst.ringVa        = gWifi.hw.dmaVa + kOffCeRingsBase + dstSlot * 0x1000u;
    rx.dst.ringIova      = gWifi.hw.dmaIova + kOffCeRingsBase + dstSlot * 0x1000u;
    rx.dst.hwPtrVa       = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffCePtrShadow + dstSlot * 64u);
    rx.dst.hwPtrIova     = gWifi.hw.dmaIova + kOffCePtrShadow + dstSlot * 64u;

    rx.status.pipe          = pipe;
    rx.status.isDst         = true;
    rx.status.r0            = ceDstStR0(pipe);
    rx.status.r2            = ceDstStR2(pipe);
    rx.status.shadowIdx     = stShadowIdx;
    rx.status.nent          = nent;
    rx.status.esz           = 4u;
    rx.status.ringSizeWords = nent * 4u;
    rx.status.ringId        = 100u + pipe;
    rx.status.ringVa        = gWifi.hw.dmaVa + kOffCeRingsBase + stSlot * 0x1000u;
    rx.status.ringIova      = gWifi.hw.dmaIova + kOffCeRingsBase + stSlot * 0x1000u;
    rx.status.hwPtrVa       = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffCePtrShadow + stSlot * 64u);
    rx.status.hwPtrIova     = gWifi.hw.dmaIova + kOffCePtrShadow + stSlot * 64u;

    rx.bufVa     = gWifi.hw.dmaVa + bufOff;
    rx.bufIova   = gWifi.hw.dmaIova + bufOff;
    rx.bufStride = bufStride;
    rx.maxPkt    = maxPkt;

    memset(rx.dst.ringVa, 0, nent * 8u);
    memset(rx.status.ringVa, 0, nent * 16u);
    wifiCleanInvDcache(rx.dst.ringVa, nent * 8u);
    wifiCleanInvDcache(rx.status.ringVa, nent * 16u);

    srngProgramDst(rx.status);
    srngProgramSrc(rx.dst);

    // Program CE_DST MAX_BUFFER_LENGTH at R0 + 0xb0 (hal_srng_setup_idx @ 0x425ea8)
    uint32_t maxLenReg = barRd32(gWifi.barVa, rx.dst.r0 + 0xb0u);
    barWr32(gWifi.barVa, rx.dst.r0 + 0xb0u, encodeCeDstMaxBufLen(maxLenReg, static_cast<uint16_t>(maxPkt)));

    for (uint32_t i = 0; i < nent - 1u; ++i) ceRxReplenishOne(rx);
    srngWriteDoorbell(rx.dst, rx.dst.hp);
}

void dumpOneSrng(const char *name, const SrngRing &r) {
    if (!r.r0 || !r.hwPtrVa) return;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    uint32_t baseL = barRd32(gWifi.barVa, r.r0 + 0x00u);
    uint32_t misc  = barRd32(gWifi.barVa, r.r0 + 0x10u);
    uint32_t r2Hp  = barRd32(gWifi.barVa, r.r2 + 0x00u);
    uint32_t r2Tp  = barRd32(gWifi.barVa, r.r2 + 0x04u);
    sm8845_usbcon_printf("[wifi]   %-10s base=%08x misc=%08x R2(hp=%u tp=%u) dmaPtr=%u sw(hp=%u tp=%u)\r\n",
                         name, baseL, misc, r2Hp, r2Tp, *r.hwPtrVa, r.hp, r.tp);
}

void wifiDumpCeRegs(const char *tag) {
    if (!wifiEnsureBar()) return;
    sm8845_usbcon_printf("[wifi] CE SRNG dump [%s]:\r\n", tag);
    dumpOneSrng("CE2_DST", gWifi.ce2.dst);
    dumpOneSrng("CE2_ST",  gWifi.ce2.status);
    dumpOneSrng("CE3_SRC", gWifi.ce3.src);
    dumpOneSrng("CE4_SRC", gWifi.ce4.src);
    dumpOneSrng("CE1_ST",  gWifi.ce1.status);
    dumpOneSrng("CE7_ST",  gWifi.ce7.status);
    opd2515_wifi_dump_smmu_status(tag);
}

void wifiDumpDpRegs(const char *tag) {
    if (!wifiEnsureBar()) return;
    sm8845_usbcon_printf("[wifi] DP SRNG dump [%s] (umac=%u dpReady=%u httVer=%u):\r\n",
                         tag, gWifi.umacDpReady ? 1u : 0u, gWifi.dpReady ? 1u : 0u, gWifi.httVerOk ? 1u : 0u);
    sm8845_usbcon_printf("[wifi]   WBM_EN     000=0x%08x 004=0x%08x 014=0x%08x 020=0x%08x 030=0x%08x idleSt=0x%08x\r\n",
                         barRd32(gWifi.barVa, kBarWbmGlobalCtrl),
                         barRd32(gWifi.barVa, kBarWbmIdleLinkCtrl),
                         barRd32(gWifi.barVa, kBarWbmInRelEn),
                         barRd32(gWifi.barVa, kBarWbmLinkEn),
                         barRd32(gWifi.barVa, kBarWbmOutRelEn),
                         barRd32(gWifi.barVa, kBarWbmIdleStatus));
    dumpOneSrng("WBM_IDLE", gWifi.dpWbmIdle);
    dumpOneSrng("SW2WBM",   gWifi.dpSw2Wbm);
    dumpOneSrng("TCL0",     gWifi.dpTcl0);
    dumpOneSrng("WBM2SW0",  gWifi.dpWbm2Sw0);
    dumpOneSrng("REO2SW1",  gWifi.dpReo2Sw1);
    dumpOneSrng("REO_EXC",  gWifi.dpReoExc);
    dumpOneSrng("WBM2SW3",  gWifi.dpWbm2Sw3);
    if (gWifi.rxdmaHpVa && gWifi.rxdmaTpVa) {
        wifiCleanInvDcache(gWifi.rxdmaTpVa, 64u);
        sm8845_usbcon_printf("[wifi]   RXDMA_BUF  swHp=%u dmaHp=%u dmaTp=%u repl=%u\r\n",
                             gWifi.rxdmaHp, *gWifi.rxdmaHpVa, *gWifi.rxdmaTpVa, gWifi.rxdmaReplenished);
    }
    if (gWifi.rxdmaMacHpVa && gWifi.rxdmaMacTpVa) {
        wifiCleanInvDcache(gWifi.rxdmaMacHpVa, 128u);
        sm8845_usbcon_printf("[wifi]   RXDMA_MAC0 dmaHp=%u dmaTp=%u\r\n",
                             *gWifi.rxdmaMacHpVa, *gWifi.rxdmaMacTpVa);
    }
    if (gWifi.mgmtRxHpVa && gWifi.mgmtRxTpVa) {
        wifiCleanInvDcache(gWifi.mgmtRxTpVa, 64u);
        sm8845_usbcon_printf("[wifi]   MGMT_SRNG  ready=%u swHp=%u dmaHp=%u dmaTp=%u reap=%u evts=%u\r\n",
                             gWifi.mgmtRxSrngReady ? 1u : 0u, gWifi.mgmtRxHp, *gWifi.mgmtRxHpVa,
                             *gWifi.mgmtRxTpVa, gWifi.mgmtRxSrngReapCount, gWifi.mgmtRxSrngReapEvts);
    }
    sm8845_usbcon_printf("[wifi]   TCL_BANK0=0x%08x REO_GEN=0x%08x IX2=0x%08x IX3=0x%08x\r\n",
                         barRd32(gWifi.barVa, kBarTclBank0),
                         barRd32(gWifi.barVa, kBarReoGeneralEnable),
                         barRd32(gWifi.barVa, kBarReoDstCtrlIx2),
                         barRd32(gWifi.barVa, kBarReoDstCtrlIx3));
    sm8845_usbcon_printf("[wifi]   stats: txOk=%llu txComp=%llu txDrop=%llu rxOk=%llu rxExc=%llu rxRel=%llu rxErr=%llu linkD=%llu eapol=%u/%u reoBa=%u/%u(st=%u) rxBa=%u/%u(del=%u)\r\n",
                         (unsigned long long)gWifi.dpTxOk, (unsigned long long)gWifi.dpTxComp,
                         (unsigned long long)gWifi.dpTxDrop, (unsigned long long)gWifi.dpRxOk,
                         (unsigned long long)gWifi.dpRxExc, (unsigned long long)gWifi.dpRxRel,
                         (unsigned long long)gWifi.dpRxErr, (unsigned long long)gWifi.dpRxLinkDescs,
                         gWifi.eapolRxCount, gWifi.eapolTxCount,
                         gWifi.dpReoAddbaSent, gWifi.dpReoAddbaCount, gWifi.dpReoStReaped,
                         gWifi.rxAddbaReqCount, gWifi.rxAddbaRespSent, gWifi.rxDelbaCount);
    opd2515_wifi_dump_smmu_status(tag);
}

bool wifiInitCe() {
    if (!wifiEnsureBar()) return false;
    ceSetupTxPipe(gWifi.ce3, 3u, 32u, 0u, 32u, kOffCe3TxBufs, 4096u, 3520u);
    ceSetupTxPipe(gWifi.ce4, 4u, 64u, 1u, 33u, kOffCe4TxBufs,  512u,  256u);
    ceSetupRxPipe(gWifi.ce1, 1u, 32u, 2u, 3u, 28u, 29u, kOffCe1RxBufs, 2048u, 2048u);
    ceSetupRxPipe(gWifi.ce7, 7u, 32u, 4u, 5u, 36u, 37u, kOffCe7RxBufs, 2048u, 2048u);
    ceSetupRxPipe(gWifi.ce2, 2u, 64u, 6u, 7u, 30u, 31u, kOffCe2RxBufs, 4096u, 3520u);

    gWifi.ceReady = true;
    gWifi.htcReady = false;
    gWifi.wmiSvcReady = false;
    gWifi.wmiReady = false;
    gWifi.chanListSent = false;
    gWifi.vdevCreated = false;
    gWifi.umacDpReady = false;
    gWifi.dpReady = false;
    gWifi.mgmtRxSrngReady = false;
    gWifi.httVerOk = false;
    gWifi.hostMemAllocOff = 0u;
    gWifi.numMemReqs = 0u;
    gWifi.numChunks = 0u;
    sm8845_usbcon_printf("[wifi] CE SRNGs UP (CE2_DST max_buf=0x%04x)\r\n",
                         barRd32(gWifi.barVa, ceDstR0(2u) + 0xb0u) & 0xffffu);
    return true;
}

uint32_t ceTxFreeSlots(const CeTxPipe &tx) {
    if (!gWifi.ceReady || !tx.src.hwPtrVa || tx.src.esz == 0u || tx.src.nent < 2u) return 0u;
    wifiCleanInvDcache(tx.src.hwPtrVa, 64u);
    uint32_t hwTp = *tx.src.hwPtrVa;
    // A latched fault already makes the fallback fail. Never re-read BAR to diagnose it.
    if (!validTxTail(tx.src, hwTp)) return 0u;
    uint32_t usedWords = (tx.src.hp >= hwTp) ? (tx.src.hp - hwTp) : (tx.src.ringSizeWords - hwTp + tx.src.hp);
    uint32_t used = usedWords / tx.src.esz;
    uint32_t usable = tx.src.nent - 1u;
    return (used < usable) ? (usable - used) : 0u;
}

bool ceSendPacket(CeTxPipe &tx, const uint8_t *data, uint32_t len, uint16_t metaInfo = 0u) {
    if (!gWifi.ceReady || len == 0u || len > tx.maxPkt) return false;
    uint32_t nextHp = (tx.src.hp + tx.src.esz) % tx.src.ringSizeWords;
    bool hasSpace = false;
    for (unsigned wait = 0; wait < 200u; ++wait) {
        wifiCleanInvDcache(tx.src.hwPtrVa, 64u);
        uint32_t hwTp = *tx.src.hwPtrVa;
        uint32_t r2Tp = barRd32(gWifi.barVa, tx.src.r2 + 4u);
        if (!validTxTail(tx.src, hwTp, true, r2Tp)) return false;
        if (nextHp != hwTp && nextHp != r2Tp) { hasSpace = true; break; }
        IOSleep(1);
    }
    if (!hasSpace) {
        gWifi.ceTxFullCnt++;
        if (gWifi.ceTxFullCnt <= 8u || (gWifi.ceTxFullCnt & 0x3fu) == 0u) {
            sm8845_usbcon_printf("[wifi] WARNING: CE TX ring full (hp=%u len=%u cnt=%u)\r\n",
                                 tx.src.hp, len, gWifi.ceTxFullCnt);
        }
        return false;
    }
    uint32_t slot = tx.swIdx;
    uint8_t *va   = tx.bufVa   + static_cast<uint64_t>(slot) * tx.bufStride;
    uint64_t iova = tx.bufIova + static_cast<uint64_t>(slot) * tx.bufStride;
    memcpy(va, data, len);
    wifiCleanInvDcache(va, len);

    uint32_t *desc = reinterpret_cast<uint32_t *>(tx.src.ringVa) + tx.src.hp;
    encodeCeSrcDesc(desc, iova, static_cast<uint16_t>(len), metaInfo);
    wifiCleanInvDcache(desc, 16u);

    tx.src.hp = nextHp;
    tx.swIdx  = (slot + 1u) & (tx.src.nent - 1u);
    tx.txCount++;
    srngWriteDoorbell(tx.src, tx.src.hp);
    return true;
}

uint32_t cePollRxOne(CeRxPipe &rx, uint8_t *outBuf, uint32_t outMax) {
    if (!gWifi.ceReady) return 0u;
    const uint32_t hwHp = destinationHead(rx.status);
    if (hwHp == rx.status.tp) return 0u;

    const uint32_t *desc = reinterpret_cast<const uint32_t *>(rx.status.ringVa) + rx.status.tp;
    // Never write back to HW-owned 16B status descriptors: a 64B dc civac on a dirty line
    // would clobber adjacent descriptors concurrently written by WCN7750 DMA.
    wifiCleanInvDcache(desc, 16u);
    uint32_t w0 = desc[0];
    uint32_t len = (w0 >> 16) & 0xffffu;

    uint32_t slot = rx.swReapIdx;
    uint8_t *va   = rx.bufVa + static_cast<uint64_t>(slot) * rx.bufStride;
    uint32_t copied = 0u;
    if (len > 0u && len <= rx.maxPkt) {
        wifiCleanInvDcache(va, len);
        if (outBuf && outMax > 0u) {
            copied = len < outMax ? len : outMax;
            memcpy(outBuf, va, copied);
        }
    } else if (len > rx.maxPkt) {
        gWifi.ceRxTruncDrop++;
    }

    rx.swReapIdx = (slot + 1u) & (rx.dst.nent - 1u);
    rx.status.tp = (rx.status.tp + rx.status.esz) % rx.status.ringSizeWords;
    rx.rxCount++;

    srngWriteDoorbell(rx.status, rx.status.tp);
    ceRxReplenishOne(rx);
    srngWriteDoorbell(rx.dst, rx.dst.hp);
    return (outBuf && outMax > 0u) ? copied : ((len <= rx.maxPkt) ? len : 0u);
}

// ---- REO_CMD (ring_id=20) & REO_STATUS (ring_id=21) helpers for hardware RX Block Ack ----
void dpReapReoStatus() {
    if (!gWifi.umacDpReady || !gWifi.dpReoSt.ringVa) return;
    SrngRing &r = gWifi.dpReoSt;
    const uint32_t hwHp = destinationHead(r);
    uint32_t cnt = 0u;
    while (r.tp != hwHp && cnt < 32u) {
        const uint32_t *status = reinterpret_cast<const uint32_t *>(r.ringVa) + r.tp;
        wifiCleanInvDcache(status, 112u);
        uint16_t cmdNum = static_cast<uint16_t>(status[2] & 0xffffu);
        uint8_t execSt = static_cast<uint8_t>((status[2] >> 26) & 3u);
        opd_wifi_fault_note(WF_REO, cmdNum, execSt);
        __atomic_fetch_add(&gWifi.reoStatus[execSt], 1u, __ATOMIC_RELAXED);
        if (gWifi.reoStatusLogQuota > 0u) {
            gWifi.reoStatusLogQuota--;
            uint32_t ssn = status[4] & 0xfffu;
            uint32_t fio = status[22] & 0xffffffu;
            uint32_t bar = status[22] >> 24;
            uint32_t dup = status[21] >> 16;
            uint32_t j2k = status[21] & 0xfu;
            uint32_t hol = (status[26] >> 12) & 0xffffu;
            sm8845_usbcon_printf(
                "[wifi] REO_ST cmd=%u exec=%u ssn=%u fio=%u bar=%u mpdus=%u msdus=%u bytes=%u dup=%u j2k=%u hol=%u\r\n",
                cmdNum, execSt, ssn, fio, bar, status[23], status[24], status[25], dup, j2k, hol);
        }
        r.tp = (r.tp + r.esz) % r.ringSizeWords;
        gWifi.dpReoStReaped++;
        cnt++;
    }
    if (cnt > 0u) srngWriteDoorbell(r, r.tp);
}

uint64_t wifiPeerReoQdescIova(uint8_t vdevId, const uint8_t mac[6], uint8_t tid) {
    if (tid > 15u || !gWifi.hw.dmaIova) return 0u;
    uint32_t tidOff = reoQdescSizeForTid(16u) + static_cast<uint32_t>(tid) * reoQdescSizeForTid(0u);
    if (vdevId == 0u) {
        uint32_t off = gWifi.staReoPool.offsetForTid(tid);
        if (off) return gWifi.hw.dmaIova + off;
        return gWifi.hw.dmaIova + kOffReoQdescs + tidOff;
    }
    if (vdevId == 1u && mac) {
        for (uint32_t i = 0u; i < kAwdlHwMaxPeers; ++i) {
            if (gWifi.awdlHwPeers[i].state == opd2515_awdl::kAwdlHwLive &&
                memcmp(gWifi.awdlHwPeers[i].mac, mac, 6u) == 0) {
                return gWifi.hw.dmaIova + kOffAwdlReoQdescs + i * kAwdlReoPeerStride + tidOff;
            }
        }
    }
    return 0u;
}

// Forward declarations used by Block Ack ADDBA handler
bool wmiSendCmd(uint32_t cmdId, const uint8_t *tlvBuf, uint32_t tlvLen);
bool wifiSendMgmtFrameOnVdev(uint32_t vdevId, const uint8_t *frm, uint32_t frmLen, uint32_t freqMhz, bool isAwdl);

bool wifiReoSendUpdateRxQueue(uint64_t qdescIova, uint32_t baWinSize, uint16_t ssn = 0xffffu, bool setSvld = false) {
    if (!gWifi.umacDpReady || !gWifi.dpReoCmd.ringVa || !qdescIova) return false;
    dpReapReoStatus();
    SrngRing &r = gWifi.dpReoCmd;
    uint32_t nextHp = (r.hp + r.esz) % r.ringSizeWords;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    if (nextHp == *r.hwPtrVa) return false;
    uint32_t *desc = reinterpret_cast<uint32_t *>(r.ringVa) + r.hp;
    if (gWifi.dpReoCmdSeq == 0u) gWifi.dpReoCmdSeq = 1u;
    encodeReoCmdUpdateRxQueueBe(desc, gWifi.dpReoCmdSeq++, qdescIova, baWinSize, true, ssn, setSvld);
    wifiCleanInvDcache(desc, 40u);
    r.hp = nextHp;
    srngWriteDoorbell(r, r.hp);
    gWifi.dpReoAddbaSent++;
    return true;
}

bool wifiReoSendGetQueueStats(uint64_t qdescIova) {
    if (!gWifi.umacDpReady || !gWifi.dpReoCmd.ringVa || !qdescIova) return false;
    dpReapReoStatus();
    SrngRing &r = gWifi.dpReoCmd;
    uint32_t nextHp = (r.hp + r.esz) % r.ringSizeWords;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    if (nextHp == *r.hwPtrVa) return false;
    uint32_t *desc = reinterpret_cast<uint32_t *>(r.ringVa) + r.hp;
    if (gWifi.dpReoCmdSeq == 0u) gWifi.dpReoCmdSeq = 1u;
    encodeReoCmdGetQueueStatsBe(desc, gWifi.dpReoCmdSeq++, qdescIova, false);
    wifiCleanInvDcache(desc, 40u);
    r.hp = nextHp;
    srngWriteDoorbell(r, r.hp);
    return true;
}

// Update peer REO RX reorder queue descriptor on ADDBA/DELBA:
// - STA (vdev 0): allocate a non-overlapping 512 B descriptor from staReoPool and bind via
//   WMI_PEER_REORDER_QUEUE_SETUP_CMDID (0x6013) so WCN7750 REO never reuses a stale cached qdesc.
// - AWDL (vdev 1): update in-place via REO_CMD_UPDATE_RX_QUEUE + WMI 0x6026.
__attribute__((noinline))
bool wifiUpdatePeerReoBaWindow(uint8_t vdevId, const uint8_t mac[6], uint8_t tid,
                               uint16_t baWinSize, uint16_t ssn, bool *outWmiOk = nullptr, uint64_t *outQIova = nullptr) {
    if (vdevId > 1u || !mac || tid > 15u) return false;
    uint64_t qIova = wifiPeerReoQdescIova(vdevId, mac, tid);
    if (!qIova) return false;
    bool reoOk = true;
    bool wmiOk = true;
    if (vdevId == 0u) {
        // Ignore HTT_T2H_RX_ADDBA follow-up (ssn=0xffff) after ADDBA_REQ already bound a fresh qdesc.
        if (ssn == 0xffffu && baWinSize >= 2u) {
            if (outWmiOk) *outWmiOk = true;
            if (outQIova) *outQIova = qIova;
            return true;
        }
        const uint32_t size = reoQdescSizeForTid(tid);
        if (size != kFreshReoStride) return false;
        if (gWifi.staReoPool.capacity == 0u) gWifi.staReoPool.init(kFreshReoBase, kFreshReoStride, kFreshReoCount);
        const uint32_t offset = gWifi.staReoPool.allocForTid(tid);
        if (!offset || offset + size > gWifi.hw.dmaSize) return false;
        auto *desc = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + offset);
        encodeReoQdescBe(desc, tid, baWinSize, ssn);
        wifiCleanInvDcache(desc, size);
        qIova = gWifi.hw.dmaIova + offset;
        uint8_t wmiBuf[40];
        uint32_t wlen = buildWmiPeerReoSetupSingleCmd(wmiBuf, vdevId, mac, tid, qIova, tid, baWinSize, 1u);
        wmiOk = (wlen > 0u) && wmiSendCmd(kWmiCmdPeerReoSetupSingle, wmiBuf, wlen);
    } else {
        reoOk = wifiReoSendUpdateRxQueue(qIova, baWinSize, ssn, false);
        uint8_t wmiBuf[64];
        PeerReoQueueParam qp = { tid, qIova, tid, baWinSize, 1u };
        uint32_t wlen = buildWmiPeerMultiReoSetupCmd(wmiBuf, sizeof(wmiBuf), vdevId, mac, &qp, 1u);
        wmiOk = (wlen > 0u) && wmiSendCmd(kWmiCmdPeerMultiReoSetup, wmiBuf, wlen);
    }
    opd_wifi_fault_note(WF_WMI_REO, vdevId, tid, reoOk, wmiOk);
    if (outWmiOk) *outWmiOk = wmiOk;
    if (outQIova) *outQIova = qIova;
    return reoOk;
}

void wifiRecordHttPeerMap(const HttPeerMapInfo &pm) {
    int freeSlot = -1;
    for (uint32_t i = 0u; i < 16u; ++i) {
        if (gWifi.httPeerMap[i].inUse) {
            if (gWifi.httPeerMap[i].peerId == pm.peerId ||
                (gWifi.httPeerMap[i].vdevId == pm.vdevId && memcmp(gWifi.httPeerMap[i].mac, pm.mac, 6u) == 0)) {
                gWifi.httPeerMap[i].vdevId = pm.vdevId;
                gWifi.httPeerMap[i].peerId = pm.peerId;
                memcpy(gWifi.httPeerMap[i].mac, pm.mac, 6u);
                return;
            }
        } else if (freeSlot < 0) {
            freeSlot = static_cast<int>(i);
        }
    }
    uint32_t slot = (freeSlot >= 0) ? static_cast<uint32_t>(freeSlot) : (pm.peerId & 15u);
    gWifi.httPeerMap[slot].inUse  = true;
    gWifi.httPeerMap[slot].vdevId = pm.vdevId;
    gWifi.httPeerMap[slot].peerId = pm.peerId;
    memcpy(gWifi.httPeerMap[slot].mac, pm.mac, 6u);
}

void wifiHandleHttRxAddba(const HttRxAddbaInfo &a) {
    gWifi.dpReoAddbaCount++;
    uint8_t vdevId = 0xffu;
    const uint8_t *mac = nullptr;
    for (uint32_t i = 0u; i < 16u; ++i) {
        if (gWifi.httPeerMap[i].inUse && gWifi.httPeerMap[i].peerId == a.peerId) {
            vdevId = gWifi.httPeerMap[i].vdevId;
            mac    = gWifi.httPeerMap[i].mac;
            break;
        }
    }
    bool wmiOk = false;
    const uint16_t win = vdevId == 0u ? rxBaWindow(a.winSize, gWifi.staBaForJoin) : a.winSize;
    if (!win) return;
    bool ok = (vdevId <= 1u && mac) ? wifiUpdatePeerReoBaWindow(vdevId, mac, a.tid, win, 0xffffu, &wmiOk) : false;
    if (gWifi.dpReoAddbaLogged < 16u) {
        gWifi.dpReoAddbaLogged++;
        sm8845_usbcon_printf("[wifi] HTT RX_ADDBA peerId=%u vdev=%u tid=%u win=%u -> REO=%u WMI=%u\r\n",
                             a.peerId, vdevId, a.tid, a.winSize, ok ? 1u : 0u, wmiOk ? 1u : 0u);
    }
}

// Held around every change of the peer table and the clock in gWifi.awdl. Only the worker thread changes them, so it reads them
// without the lock; opd2515_wifi_awdl_tx_eth() runs on the network's threads and reads them with it. AwdlPeerEntry::lastUnicastMs
// is only used by the worker and needs no lock. Nothing that takes gWifi.lock
// itself may be called inside.
struct AwdlStateGuard {
    IOLock *held = gWifi.lock;
    AwdlStateGuard() { if (held) IOLockLock(held); }
    ~AwdlStateGuard() { if (held) IOLockUnlock(held); }
    AwdlStateGuard(const AwdlStateGuard &) = delete;
    AwdlStateGuard &operator=(const AwdlStateGuard &) = delete;
};

// Whether a frame for `dst` may go on the ring at `cntvct` on a shared channel. gWifi.lock is held.
bool wifiAwdlMayRingAt(const uint8_t *dst, uint64_t cntvct) {
    return gWifi.awdl.mayRingNow(dst, cntvct, opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz), gWifi.awdlUni.tune.sameTailTu);
}

bool wifiAwdlMayRingNow(const uint8_t *dst) {
    uint64_t cntvct = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
    return wifiAwdlMayRingAt(dst, cntvct);
}

// What `txmode 4` has to know about a device. gWifi.lock is held.
__attribute__((noinline))
AwdlRingDev wifiAwdlRingDev(const uint8_t *dst) {
    const auto *h = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, dst);
    AwdlRingDev d;
    d.peer = h && h->ready && !h->kicked;
    d.dense = gWifi.awdl.isDense(dst, opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz));
    d.deferred = gWifi.awdlDefer.waiting(dst);
    return d;
}

// The ring has no more frames of awdl0 than this in `txmode 4`, so that en0 finds slots at any time.
constexpr uint32_t kAwdlDirectSlots = kDpTxCount / 4u * 3u;
bool wifiAwdlRingFull() { return __atomic_load_n(&gWifi.txSlots.ours, __ATOMIC_RELAXED) >= kAwdlDirectSlots; }

// Worker thread. With `hold`, no AWDL frame is put on the TCL ring once this returns, so none is for a peer or a vdev that the
// caller deletes or stops next. The caller lets frames through again when the interface is up.
void wifiAwdlHoldRing(bool hold) {
    if (gWifi.txLock) IOLockLock(gWifi.txLock);
    __atomic_store_n(&gWifi.awdlRingHeld, hold, __ATOMIC_RELAXED);
    if (gWifi.txLock) IOLockUnlock(gWifi.txLock);
}

// Unicast traffic from an AWDL peer: keeps its firmware slot from being given to another device.
void wifiNoteAwdlHwPeer(const uint8_t mac[6], uint16_t baAdd, uint16_t baDel) {
    opd2515_awdl::AwdlHwSlot *h = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, mac);
    if (!h) return;
    h->baTids = static_cast<uint16_t>((h->baTids | baAdd) & ~baDel);
    h->lastDataMs = wifiNowMs();
}

// Handle incoming IEEE 802.11 Block Ack Action frames (Category 3: ADDBA_REQ / DELBA) on both vdev 0 (en0) and vdev 1 (awdl0).
// Supports both cleartext and 802.11w PMF Protected (fc[1]&0x40, 8B CCMP IV prefix, 49B Protected ADDBA Resp per stock seq 1628).
__attribute__((noinline))
void wifiHandleBlockAckAction(const uint8_t *frm, uint32_t frmAvail) {
    if (!frm) return;
    const uint32_t actOff = (frm[1] & 0x40u) ? 32u : 24u;
    if (frmAvail < actOff + 6u || frm[actOff] != 0x03u) return;
    const uint8_t *da = frm + 4u;
    const uint8_t *sa = frm + 10u;
    uint8_t vdevId = 0xffu;
    const uint8_t *selfMac = nullptr;
    const uint8_t *bssid   = nullptr;
    uint32_t txFreq        = 0u;
    if (gWifi.staState >= OPD_STA_ASSOC &&
        memcmp(da, gWifi.macAddr, 6u) == 0 && memcmp(sa, gWifi.connBssid, 6u) == 0) {
        vdevId  = 0u;
        selfMac = gWifi.macAddr;
        bssid   = gWifi.connBssid;
        txFreq  = 0u; // vdev 0 home channel (stock seq 1766 chanFreq=0)
    } else if (gWifi.awdlVdevUp && memcmp(da, gWifi.awdlMac, 6u) == 0) {
        vdevId  = 1u;
        selfMac = gWifi.awdlMac;
        bssid   = opd2515_awdl::kAwdlBssid;
        txFreq  = gWifi.awdlFreqMhz;
    }
    if (vdevId > 1u) return;

    if (frm[actOff + 1u] == 0x00u) {
        auto req = opd2515_wpa2::parseAddbaReqFrame(frm, frmAvail);
        if (!req.valid) return;
        gWifi.rxAddbaReqCount++;
        if (vdevId == 1u) gWifi.awdlAddbaTid[req.tid & 15u]++;
        const uint16_t win = rxBaWindow(req.bufSize, vdevId == 0u ? gWifi.staBaForJoin : 64u);
        bool wmiOk = false;
        uint64_t qIova = 0u;
        bool reoOk = win && wifiUpdatePeerReoBaWindow(vdevId, sa, req.tid, win, req.ssn, &wmiOk, &qIova);
        const bool decline = !reoOk || !wmiOk;
        if (vdevId == 1u) wifiNoteAwdlHwPeer(sa, decline ? 0u : static_cast<uint16_t>(1u << (req.tid & 15u)), 0u);
        const bool pmfProt = (vdevId == 0u && gWifi.connPmf && gWifi.wpa2.hasPtk);
        uint8_t resp[56];
        // Advertise amsdu=0 (matching stock seq 1766) so RX MPDUs stay <= 1600B (< kDpBufStride=2048B)
        uint32_t rlen = opd2515_wpa2::buildAddbaRespFrame(
            resp, sizeof(resp), sa, selfMac, bssid,
            (vdevId == 1u) ? gWifi.awdl.tx80211Seq++ : gWifi.mgmtSeqNum++,
            req.dialogToken, decline ? 37u : 0u, req.tid, win ? win : 64u, false, 0u, pmfProt);
        if (vdevId == 1u) {
            gWifi.awdlAddba.sent(sa, req.dialogToken, req.tid, decline ? 37u : 0u, win ? win : 64u,
                                 0x8000u | (gWifi.mgmtDescSeq & 0x7fffu), wifiNowMs());
        }
        bool txOk = (rlen > 0u) && wifiSendMgmtFrameOnVdev(vdevId, resp, rlen, txFreq, vdevId == 1u);
        if (txOk) gWifi.rxAddbaRespSent++;
        else if (vdevId == 1u) gWifi.awdlAddba.forget(sa, req.tid);
        const uint32_t desc = ((gWifi.mgmtDescSeq - 1u) & 0x7fffu) | (vdevId ? 0x8000u : 0u);
        opd_wifi_fault_note(WF_ADDBA, req.tid, win, (reoOk | (wmiOk << 1) | (txOk << 2)),
                            txOk ? desc : UINT32_MAX);
        if (gWifi.rxAddbaLogged < 64u) {
            gWifi.rxAddbaLogged++;
            sm8845_usbcon_printf(
                "[wifi] RX ADDBA_REQ vdev=%u pmf=%u tid=%u tok=%u win=%u->%u ssn=%u q=0x%llx -> REO=%u WMI=%u RESP=%u\r\n",
                vdevId, pmfProt ? 1u : 0u, req.tid, req.dialogToken, req.bufSize, win, req.ssn,
                static_cast<unsigned long long>(qIova),
                reoOk ? 1u : 0u, wmiOk ? 1u : 0u, txOk ? 1u : 0u);
        }
    } else if (frm[actOff + 1u] == 0x02u) {
        auto del = opd2515_wpa2::parseDelbaFrame(frm, frmAvail);
        if (!del.valid || !del.initiator) return;
        gWifi.rxDelbaCount++;
        bool wmiOk = false;
        bool reoOk = wifiUpdatePeerReoBaWindow(vdevId, sa, del.tid, 1u, 0xffffu, &wmiOk);
        if (vdevId == 1u) {
            wifiNoteAwdlHwPeer(sa, 0u, static_cast<uint16_t>(1u << (del.tid & 15u)));
            gWifi.awdlAddba.forget(sa, del.tid);
        }
        if (gWifi.rxAddbaLogged < 64u) {
            gWifi.rxAddbaLogged++;
            sm8845_usbcon_printf("[wifi] RX DELBA vdev=%u tid=%u reason=%u -> REO=%u WMI=%u\r\n",
                                 vdevId, del.tid, del.reason, reoOk ? 1u : 0u, wmiOk ? 1u : 0u);
        }
    }
}

// Answers an SA Query Request (802.11w, category 8) on vdev 0. With an IGTK installed the firmware answers it and passes neither
// requests nor responses on, so rxSaQueryCount stays 0 there.
__attribute__((noinline))
void wifiHandleSaQueryAction(const uint8_t *frm, uint32_t frmAvail) {
    if (gWifi.staState < OPD_STA_ASSOC || !frm) return;
    if (memcmp(frm + 4u, gWifi.macAddr, 6u) != 0 || memcmp(frm + 10u, gWifi.connBssid, 6u) != 0) return;
    uint8_t transId[2] = {};
    if (!opd2515_wpa2::parseSaQueryReqFrame(frm, frmAvail, transId)) return;
    gWifi.rxSaQueryCount++;
    const bool pmfProt = gWifi.connPmf && gWifi.wpa2.hasPtk;
    uint8_t resp[48];
    uint32_t rlen = opd2515_wpa2::buildSaQueryRespFrame(
        resp, sizeof(resp), gWifi.connBssid, gWifi.macAddr, gWifi.connBssid,
        gWifi.mgmtSeqNum++, transId, pmfProt);
    bool txOk = (rlen > 0u) && wifiSendMgmtFrameOnVdev(0u, resp, rlen, 0u, false);
    if (gWifi.rxSaQueryCount <= 8u) {
        sm8845_usbcon_printf("[wifi] RX SA_QUERY_REQ #%u tid=%02x%02x pmf=%u -> RESP=%u\r\n",
                             gWifi.rxSaQueryCount, transId[0], transId[1], pmfProt ? 1u : 0u, txOk ? 1u : 0u);
    }
}

// ---- HTT T2H handler (CE1 RX) ----
void httPollEvents(bool verbose) {
    dpReapReoStatus();
    for (unsigned i = 0; i < 8u; ++i) {
        uint32_t got = cePollRxOne(gWifi.ce1, gWifi.httRxRaw, sizeof(gWifi.httRxRaw));
        if (got < 12u) break; // 8B HTC hdr + >=4B HTT payload
        const uint8_t *p = gWifi.httRxRaw + 8u;
        uint32_t hlen = got - 8u;
        uint8_t msgType = p[0];
        if (msgType == kHttT2hVersionConf) {
            if (gWifi.httVerOk) continue;
            gWifi.httVerOk = true;
            sm8845_usbcon_printf("[wifi] HTT VERSION_CONF: major=%u minor=%u\r\n", p[1], p[2]);
        } else if (msgType == kHttT2hPeerMapV2 || msgType == kHttT2hPeerMapV3) {
            HttPeerMapInfo pm = decodeHttT2hPeerMap(p, hlen);
            if (pm.valid) wifiRecordHttPeerMap(pm);
        } else if (msgType == kHttT2hPeerUnmapV2 && hlen >= 4u) {
            uint16_t pid = static_cast<uint16_t>((rdLe32(p) >> 16) & 0xffffu);
            for (uint32_t k = 0u; k < 16u; ++k) {
                if (gWifi.httPeerMap[k].inUse && gWifi.httPeerMap[k].peerId == pid) gWifi.httPeerMap[k].inUse = false;
            }
        } else if (msgType == kHttT2hRxAddba || msgType == kHttT2hRxAddbaV2) {
            HttRxAddbaInfo addba = decodeHttT2hRxAddba(p, hlen);
            if (addba.valid) wifiHandleHttRxAddba(addba);
        } else if (verbose) {
            sm8845_usbcon_printf("[wifi] HTT T2H msg=%u len=%u w0=0x%08x\r\n", msgType, hlen, rdLe32(p));
        }
    }
    // Drain FWLog on CE7 so firmware never stalls on diag pipe
    for (unsigned i = 0; i < 8u; ++i) {
        uint32_t dumpLeft = __atomic_load_n(&gWifi.diagDumpQuota, __ATOMIC_ACQUIRE);
        uint32_t n = cePollRxOne(gWifi.ce7, dumpLeft ? gWifi.ce7Scratch : nullptr,
                                 dumpLeft ? sizeof(gWifi.ce7Scratch) : 0u);
        if (!n) break;
        gWifi.ce7RxCount++;
        if (dumpLeft && n >= 8u) {
            uint32_t show = n < 48u ? n : 48u;
            sm8845_usbcon_printf("[wifi] CE7 FWLOG len=%u:", n);
            for (uint32_t b = 0; b < show; ++b) sm8845_usbcon_printf(" %02x", gWifi.ce7Scratch[b]);
            sm8845_usbcon_printf("\r\n");
        }
    }
}

// ---- HTC layer ----
bool htcSend(uint8_t ep, const uint8_t *payload, uint16_t len) {
    uint32_t frameLen = encodeHtcFrame(gWifi.htcTxBuf, sizeof(gWifi.htcTxBuf), ep, payload, len);
    if (!frameLen) return false;
    // Direct-Link CE mapping: EP0 (HTC ctrl) and HTT EP both use CE4 (256B); WMI EP uses CE3 (3520B)
    CeTxPipe &pipe = (ep == 0u || (gWifi.httEp != 0u && ep == gWifi.httEp)) ? gWifi.ce4 : gWifi.ce3;
    return ceSendPacket(pipe, gWifi.htcTxBuf, frameLen, ep);
}

void htcParseTrailers(const uint8_t *trailer, uint32_t tlen) {
    uint32_t off = 0;
    while (off + 2u <= tlen) {
        uint8_t recId  = trailer[off];
        uint8_t recLen = trailer[off + 1u];
        off += 2u;
        if (off + recLen > tlen) break;
        if (recId == 1u) {
            for (uint32_t i = 0; i + 2u <= recLen; i += 2u) {
                if (trailer[off + i] == gWifi.wmiEp) gWifi.wmiTxCredits += trailer[off + i + 1u];
            }
        }
        off += recLen;
    }
}

uint32_t htcPollOne(uint8_t *outEp, uint8_t *outBuf, uint32_t outMax) {
    httPollEvents(false);
    uint8_t *raw = gWifi.htcRxRaw;
    uint32_t got = cePollRxOne(gWifi.ce2, raw, sizeof(gWifi.htcRxRaw));
    if (got == 0u) return 0u;
    if (got < 8u) { gWifi.htcShortRxCount++; return 0u; }

    uint8_t  ep    = raw[0];
    uint8_t  flags = raw[1];
    uint16_t plen  = rdLe16(raw + 2u);
    uint8_t  tlen  = (flags & 0x02u) ? raw[4] : 0u;
    if ((flags & 0xf0u) != 0u) gWifi.htcBundleRxCount++;
    if (8u + plen > got) plen = static_cast<uint16_t>(got - 8u);
    if (tlen > plen) tlen = 0u;
    if (tlen > 0u) htcParseTrailers(raw + 8u + plen - tlen, tlen);

    uint32_t dataLen = plen - tlen;
    if (ep == 0u) gWifi.htcEp0RxCount++;
    else if (gWifi.wmiEp != 0u && ep != gWifi.wmiEp) gWifi.htcOtherEpRxCount++;
    if (gWifi.traceEvents && (ep != gWifi.wmiEp || dataLen < 4u)) {
        uint32_t w0 = (dataLen >= 4u) ? rdLe32(raw + 8u) : 0u;
        sm8845_usbcon_printf("[wifi] HTC RX ep=%u flags=0x%02x got=%u plen=%u tlen=%u data=%u w0=0x%08x\r\n",
                             ep, flags, got, plen, tlen, dataLen, w0);
    }
    if (outEp) *outEp = ep;
    if (outBuf && outMax > 0u && dataLen > 0u) {
        uint32_t n = dataLen < outMax ? dataLen : outMax;
        memcpy(outBuf, raw + 8u, n);
        return n;
    }
    return dataLen;
}

bool htcWaitCtrlResp(uint16_t wantMsgId, uint8_t *outBuf, uint32_t outMax, uint32_t *outLen, uint32_t timeoutMs) {
    for (uint32_t ms = 0; ms < timeoutMs; ms += 2u) {
        uint8_t ep = 0xffu;
        uint32_t n = htcPollOne(&ep, outBuf, outMax);
        if (n >= 2u && ep == 0u && rdLe16(outBuf) == wantMsgId) {
            if (outLen) *outLen = n;
            return true;
        }
        IOSleep(2);
    }
    return false;
}

bool wifiRunHtcHandshake() {
    if (!gWifi.ceReady && !wifiInitCe()) return false;
    if (gWifi.htcReady) return true;

    uint8_t *buf = gWifi.htcCtrlBuf;
    const uint32_t bufCap = sizeof(gWifi.htcCtrlBuf);
    uint32_t len = 0;

    if (!htcWaitCtrlResp(kHtcMsgReady, buf, bufCap, &len, 3000u)) {
        sm8845_usbcon_printf("[wifi] HTC: TIMEOUT waiting for TARGET READY\r\n");
        wifiDumpCeRegs("htc-ready-timeout");
        return false;
    }
    gWifi.htcCreditCount = (len >= 4u) ? rdLe16(buf + 2u) : 0u;
    gWifi.htcCreditSize  = (len >= 6u) ? rdLe16(buf + 4u) : 0u;
    gWifi.htcMaxEp       = (len >= 7u) ? buf[6] : 0u;
    sm8845_usbcon_printf("[wifi] HTC READY: credits=%u size=%u maxEp=%u\r\n",
                         gWifi.htcCreditCount, gWifi.htcCreditSize, gWifi.htcMaxEp);

    auto connectSvc = [&](uint16_t svcId, uint8_t creditAlloc, const char *name, uint8_t *outEp) -> bool {
        uint8_t req[8];
        buildHtcConnectSvc(req, svcId, gWifi.disableCreditFlow, creditAlloc);
        if (!htcSend(0u, req, 8u)) return false;
        uint32_t rlen = 0;
        if (!htcWaitCtrlResp(kHtcMsgConnectSvcResp, buf, bufCap, &rlen, 2000u) || rlen < 8u) {
            sm8845_usbcon_printf("[wifi] HTC: connect %s TIMEOUT\r\n", name);
            return false;
        }
        sm8845_usbcon_printf("[wifi] HTC: %s -> status=%u ep=%u maxMsg=%u\r\n",
                             name, buf[4], buf[5], rdLe16(buf + 6u));
        if (buf[4] != 0u) return false;
        *outEp = buf[5];
        return true;
    };

    uint8_t wmiAlloc = gWifi.htcCreditCount > 255u ? 255u : static_cast<uint8_t>(gWifi.htcCreditCount);
    if (!connectSvc(kHtcSvcWmiControl, wmiAlloc, "WMI_CONTROL", &gWifi.wmiEp)) return false;
    if (!connectSvc(kHtcSvcHttData, 0u, "HTT_DATA_MSG", &gWifi.httEp)) return false;

    uint8_t comp[12];
    buildHtcSetupCompleteEx(comp, gWifi.disableCreditFlow);
    if (!htcSend(0u, comp, 12u)) return false;

    gWifi.wmiTxCredits = gWifi.htcCreditCount ? gWifi.htcCreditCount : 4u;
    gWifi.htcReady = true;
    sm8845_usbcon_printf("[wifi] HTC UP (wmiEp=%u httEp=%u)\r\n", gWifi.wmiEp, gWifi.httEp);
    return true;
}

// ---- WMI TX & Event Parsers ----
bool wmiSendCmd(uint32_t cmdId, const uint8_t *tlvBuf, uint32_t tlvLen) {
    if (__atomic_load_n(&gWifiPark, __ATOMIC_ACQUIRE) == kWifiParked) return false;
    if (!gWifi.htcReady || !gWifi.wmiEp) return false;
    uint8_t *pkt = gWifi.wmiTxBuf;
    if (4u + tlvLen > sizeof(gWifi.wmiTxBuf)) return false;
    wrLe32(pkt, cmdId);
    if (tlvLen > 0u) memcpy(pkt + 4u, tlvBuf, tlvLen);
    if (!gWifi.disableCreditFlow) {
        if (gWifi.wmiTxCredits > 0u) gWifi.wmiTxCredits--;
        else gWifi.wmiCreditStallCnt++;
    }
    return htcSend(gWifi.wmiEp, pkt, static_cast<uint16_t>(4u + tlvLen));
}

bool wmiSetVdevParam(uint32_t paramId, uint32_t val, uint32_t vdevId = 0u) {
    uint8_t buf[16];
    uint32_t len = buildWmiVdevSetParamCmd(buf, vdevId, paramId, val);
    return wmiSendCmd(kWmiCmdVdevSetParam, buf, len);
}

void parseServiceReadyEvent(const uint8_t *tlvs, uint32_t tlvLen) {
    if (tlvLen < 0x54u) return;
    uint16_t len0 = static_cast<uint16_t>(rdLe32(tlvs) & 0xffffu);
    if (4u + len0 > tlvLen) len0 = static_cast<uint16_t>(tlvLen - 4u);
    if (len0 >= 0x18u) {
        memcpy(gWifi.abiVer, tlvs + 4u, 24u);
        gWifi.hasAbiVer = true;
    }
    gWifi.swVer0 = (len0 >= 0x20u) ? rdLe32(tlvs + 0x20u) : 0u;
    gWifi.swVer1 = (len0 >= 0x24u) ? rdLe32(tlvs + 0x24u) : 0u;
    gWifi.phyCap = (len0 >= 0x2cu) ? rdLe32(tlvs + 0x2cu) : 0u;

    gWifi.numMemReqs = 0u;
    uint32_t off = 4u + ((len0 + 3u) & ~3u);
    while (off + 4u <= tlvLen) {
        uint32_t hdr = rdLe32(tlvs + off);
        uint16_t tag = static_cast<uint16_t>(hdr >> 16);
        uint16_t len = static_cast<uint16_t>(hdr & 0xffffu);
        off += 4u;
        if (off + len > tlvLen) break;
        if (tag == kTlvArrayStruc && len >= 20u && (len % 20u) == 0u && gWifi.numMemReqs == 0u) {
            if ((rdLe32(tlvs + off) & 0xffffu) == 0x10u) {
                uint32_t cnt = len / 20u;
                if (cnt > 16u) cnt = 16u;
                for (uint32_t i = 0; i < cnt; ++i) {
                    const uint8_t *e = tlvs + off + i * 20u;
                    HostMemReq &r = gWifi.memReqs[gWifi.numMemReqs++];
                    r.reqId = rdLe32(e + 4u); r.unitSize = rdLe32(e + 8u);
                    r.numUnitInfo = rdLe32(e + 12u); r.numUnits = rdLe32(e + 16u);
                }
            }
        }
        off += (len + 3u) & ~3u;
    }
    gWifi.wmiSvcReady = true;
    uint32_t hwVer = (len0 >= 0x28u) ? rdLe32(tlvs + 0x28u) : 0u;
    uint32_t brd0  = (len0 >= 0x4cu) ? rdLe32(tlvs + 0x48u) : 0u;
    uint32_t brd1  = (len0 >= 0x50u) ? rdLe32(tlvs + 0x4cu) : 0u;
    sm8845_usbcon_printf("[wifi] WMI SERVICE_READY: sw=%08x/%08x hw=%08x phyCap=0x%x brd=%08x/%08x memReqs=%u\r\n",
                         gWifi.swVer0, gWifi.swVer1, hwVer, gWifi.phyCap, brd0, brd1, gWifi.numMemReqs);
}

void parseReadyEvent(const uint8_t *tlvs, uint32_t tlvLen) {
    // Verified from qca_cld3_wcn7750.ko ready_extract_mac_addr_tlv @ 0x0f4e94 (+0x1c/+0x20)
    // and ready_extract_init_status_tlv @ 0x0f4e44 (+0x24 = 0 on SUCCESS).
    if (tlvLen < 0x28u) return;
    uint32_t m0 = rdLe32(tlvs + 0x1cu);
    uint32_t m1 = rdLe32(tlvs + 0x20u);
    uint32_t st = rdLe32(tlvs + 0x24u);
    uint8_t otpMac[6] = {
        static_cast<uint8_t>(m0), static_cast<uint8_t>(m0 >> 8),
        static_cast<uint8_t>(m0 >> 16), static_cast<uint8_t>(m0 >> 24),
        static_cast<uint8_t>(m1), static_cast<uint8_t>(m1 >> 8)
    };
    // Prefer en0's MAC so BSD en0, VDEV, 802.11 TA/SA, and EAPOL staMac match identically.
    uint8_t en0Mac[6] = {};
    if (opd2515_ethernet_get_mac(en0Mac)) {
        memcpy(gWifi.macAddr, en0Mac, 6u);
    } else if ((otpMac[0] | otpMac[1] | otpMac[2] | otpMac[3] | otpMac[4] | otpMac[5]) != 0u) {
        memcpy(gWifi.macAddr, otpMac, 6u);
    }
    gWifi.wmiInitStatus = st;
    if (st == 0u) {
        gWifi.wmiReady = true;
        opd_wifi_fault_note(WF_WMI_READY);
    } else {
        sm8845_usbcon_printf("[wifi] ERROR: WMI READY returned non-zero init_status=%u!\r\n", st);
    }
    sm8845_usbcon_printf("[wifi] WMI READY! status=%u MAC=%02x:%02x:%02x:%02x:%02x:%02x (otp=%02x:%02x:%02x:%02x:%02x:%02x)\r\n",
                         st, gWifi.macAddr[0], gWifi.macAddr[1], gWifi.macAddr[2],
                         gWifi.macAddr[3], gWifi.macAddr[4], gWifi.macAddr[5],
                         otpMac[0], otpMac[1], otpMac[2], otpMac[3], otpMac[4], otpMac[5]);
}

void wifiResetTxSlots() {
    gWifi.txSlots.reset();
    gWifi.awdlRingRep.reset();
    gWifi.awdlPeerFail.resetAll();
}

// Whether AWDL and the station are on different channels.
bool wifiAwdlCrossChan() {
    return gWifi.staState >= OPD_STA_AUTH && gWifi.connFreqMhz != 0u && gWifi.connFreqMhz != gWifi.awdlFreqMhz;
}

// An AWDL frame received at `tsfUs` on `freqMhz` shows on which channel the tablet was then.
__attribute__((noinline))
void wifiAwdlNotePresence(uint64_t tsfUs, uint32_t freqMhz, bool timed) {
    // While parked the tablet is on the AWDL channel only during visits, which say nothing about the firmware's turns.
    if (!timed || !gWifi.lock || gWifi.staState != OPD_STA_UP || gWifi.scanActive || !wifiAwdlCrossChan() || gWifi.awdlPark.parked) return;
    IOLockLock(gWifi.lock);
    if (freqMhz == gWifi.awdlFreqMhz) gWifi.awdlUni.away.here(tsfUs, wifiNowMs());
    else if (freqMhz == gWifi.connFreqMhz) gWifi.awdlUni.away.away(tsfUs);
    IOLockUnlock(gWifi.lock);
}

constexpr uint8_t kLinkTestNoAp[6] = { 0x02u, 0u, 0u, 0u, 0u, 1u }; // locally administered: no AP answers for it

// Worker thread: something shows that the AP is still there.
void wifiLinkHeard(const char *by, bool toProbe = false) {
    LinkCheck &c = gWifi.linkCheck;
    if (!c.active || c.probes == 0u || (gWifi.linkTestGone && !toProbe)) return;
    sm8845_usbcon_printf("[wifi] link check: the AP is there (%s, probe %u)\r\n", by, c.probes);
    c.heard(wifiNowMs());
}

void wifiLinkTxDone(uint32_t descId, uint32_t status) {
    if (status == 0u && gWifi.linkCheck.isProbe(descId)) wifiLinkHeard("acknowledged", true);
}

void parseMgmtRxEvent(const uint8_t *tlvs, uint32_t tlvLen) {
    if (tlvLen < 0x48u) { gWifi.mgmtDropShort++; return; }
    uint16_t len0 = static_cast<uint16_t>(rdLe32(tlvs) & 0xffffu);
    if (4u + len0 > tlvLen) { gWifi.mgmtDropShort++; return; }

    uint32_t chan    = rdLe32(tlvs + 0x04u);
    uint32_t snr     = rdLe32(tlvs + 0x08u);
    uint32_t bufLen  = rdLe32(tlvs + 0x14u);
    uint32_t status  = rdLe32(tlvs + 0x18u);
    int32_t  rssiDbm = (len0 >= 0x34u) ? static_cast<int32_t>(rdLe32(tlvs + 0x30u))
                                       : (static_cast<int32_t>(snr) - 96);
    uint32_t rxTsfL32 = (len0 >= 0x3cu) ? rdLe32(tlvs + 0x38u) : 0u;
    uint32_t freqMhz = (len0 >= 0x44u) ? rdLe32(tlvs + 0x44u) : chan;
    if (freqMhz < 2000u && chan >= 2000u) freqMhz = chan;
    if (status & 0x08u) { gWifi.mgmtDropCrc++; return; } // CRC error

    const uint8_t *frm = nullptr;
    uint32_t frmAvail = 0;
    uint32_t off = 4u + ((len0 + 3u) & ~3u);
    while (off + 4u <= tlvLen) {
        uint32_t hdr = rdLe32(tlvs + off);
        uint16_t tag = static_cast<uint16_t>(hdr >> 16);
        uint16_t len = static_cast<uint16_t>(hdr & 0xffffu);
        off += 4u;
        if (off + len > tlvLen) break;
        if (tag == kTlvArrayByte && len >= 24u) {
            frm = tlvs + off;
            frmAvail = len;
            break;
        }
        off += (len + 3u) & ~3u;
    }
    if (!frm) { gWifi.mgmtDropNoTlv++; return; }
    if (bufLen > 0u && bufLen < frmAvail) frmAvail = bufLen;
    gWifi.mgmtRxCount++;

    uint8_t subtype = frm[0] & 0xfcu;

    // Auth Response (0xb0) during AUTH phase (Open System or WPA3-SAE Dragonfly)
    if (subtype == 0xb0u && gWifi.staState == OPD_STA_AUTH) {
        if (memcmp(frm + 4u, gWifi.macAddr, 6u) == 0 && memcmp(frm + 16u, gWifi.connBssid, 6u) == 0) {
            if (gWifi.connAkm == opd2515_wpa2::kRsnAkmSae && frmAvail >= 30u &&
                rdLe16(frm + 24u) == opd2515_sae::kAuthAlgSae) {
                uint16_t saeSeq = rdLe16(frm + 26u);
                if (saeSeq == 1u) {
                    uint32_t clen = 0u;
                    auto sr = opd2515_sae::saeProcessPeerCommit(
                        &gWifi.sae, frm, frmAvail,
                        gWifi.saeConfirmTxBuf, sizeof(gWifi.saeConfirmTxBuf), &clen, gWifi.mgmtSeqNum++);
                    if (sr == opd2515_sae::kSaeRxAntiClog) {
                        gWifi.saeRxState = 1u;
                        sm8845_usbcon_printf("[wifi] SAE RX Anti-Clogging token (%u B)\r\n", gWifi.sae.antiClogLen);
                    } else if (sr == opd2515_sae::kSaeRxCommitOk) {
                        gWifi.saeConfirmTxLen = clen;
                        gWifi.saeRxState = 2u;
                        sm8845_usbcon_printf("[wifi] SAE RX Peer Commit OK (H2E=%u, confirm=%u B)\r\n",
                                             gWifi.sae.useH2e ? 1u : 0u, clen);
                    } else if (sr == opd2515_sae::kSaeRxFailed) {
                        gWifi.saeRxState = 4u;
                        sm8845_usbcon_printf("[wifi] SAE RX Peer Commit FAILED (st=%u len=%u)\r\n",
                                             rdLe16(frm + 28u), frmAvail);
                    }
                } else if (saeSeq == 2u) {
                    auto sr = opd2515_sae::saeProcessPeerConfirm(&gWifi.sae, frm, frmAvail);
                    if (sr == opd2515_sae::kSaeRxConfirmOk) {
                        gWifi.saeRxState = 3u;
                        sm8845_usbcon_printf("[wifi] SAE RX Peer Confirm OK (PMK derived!)\r\n");
                    } else if (sr == opd2515_sae::kSaeRxFailed) {
                        gWifi.saeRxState = 4u;
                        sm8845_usbcon_printf("[wifi] SAE RX Peer Confirm FAILED (wrong passphrase?)\r\n");
                    }
                }
            } else {
                uint16_t st = 0xffffu;
                if (parseAuthRespFrame(frm, frmAvail, &st)) {
                    gWifi.authRespStatus = st;
                    gWifi.gotAuthResp = true;
                    sm8845_usbcon_printf("[wifi] MGMT RX AuthResp status=%u\r\n", st);
                }
            }
        }
        return;
    }

    // Assoc / Reassoc Response (0x10 / 0x30) during ASSOC phase
    if ((subtype == 0x10u || subtype == 0x30u) && gWifi.staState == OPD_STA_ASSOC) {
        if (memcmp(frm + 4u, gWifi.macAddr, 6u) == 0 && memcmp(frm + 16u, gWifi.connBssid, 6u) == 0) {
            uint16_t st = 0xffffu, aid = 0u;
            if (parseAssocRespFrame(frm, frmAvail, &st, &aid)) {
                gWifi.assocRespStatus = st;
                gWifi.assocRespAid = aid;
                gWifi.gotAssocResp = true;
                sm8845_usbcon_printf("[wifi] MGMT RX AssocResp status=%u aid=%u\r\n", st, aid);
            }
        }
        return;
    }

    // Deauth (0xc0) / Disassoc (0xa0) from current AP (supports both cleartext and 802.11w PMF Protected)
    if ((subtype == 0xc0u || subtype == 0xa0u) && gWifi.staState >= OPD_STA_ASSOC && frmAvail >= 26u) {
        static const uint8_t kBcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
        bool daMatch = (memcmp(frm + 4u, gWifi.macAddr, 6u) == 0) || (memcmp(frm + 4u, kBcast, 6u) == 0);
        const uint32_t rOff = (frm[1] & 0x40u) ? 32u : 24u;
        if (daMatch && memcmp(frm + 16u, gWifi.connBssid, 6u) == 0 && frmAvail >= rOff + 2u) {
            uint16_t reason = rdLe16(frm + rOff);
            gWifi.staTraffic.noteDisconnect(reason);
            sm8845_usbcon_printf("[wifi] MGMT RX %s from AP reason=%u (state=%u)\r\n",
                                 subtype == 0xc0u ? "Deauth" : "Disassoc", reason, gWifi.staState);
            if (gWifi.staState == OPD_STA_UP) {
                opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_DEAUTH, reason,
                                   gWifi.connFreqMhz, gWifi.connAkm,
                                   static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                                   gWifi.connSsid, gWifi.connSsidLen);
                __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
                if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(reason);
            } else if (gWifi.staState == OPD_STA_KEYS) {
                // Fast-fail WPA2 4-way on AP rejection (e.g. wrong passphrase / MIC failure)
                int32_t res = (reason == 14u || reason == 15u || reason == 2u) ? OPD_WIFI_RES_BAD_KEY : OPD_WIFI_RES_FAIL;
                gWifi.lastConnResult = res;
                gWifi.staState = OPD_STA_IDLE;
                __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
                __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
                __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
                if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(res);
            }
        }
        return;
    }

    // Management Action (0xd0): intercept Apple AWDL PSF/MIF frames (Category 0x7f OUI 00:17:f2 08)
    if (subtype == 0xd0u) {
        if (opd2515_awdl::isAwdlActionFrame80211(frm, frmAvail)) {
            if (!gWifi.awdlEnabled) {
                gWifi.awdlActionRxWhileOff++;
                return;
            }
            uint64_t cntvct = 0u;
            __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
            uint64_t approxTsf = gWifi.awdl.clock.calibrated ? gWifi.awdl.clock.nowTsfUs(cntvct) : 0u;
            uint64_t rxTsf64 = approxTsf ? opd2515_awdl::AwdlTsfClock::reconstructRxTsf64(rxTsfL32, approxTsf)
                                         : static_cast<uint64_t>(rxTsfL32);
            wifiAwdlNotePresence(rxTsf64, freqMhz, approxTsf != 0u && rxTsfL32 != 0u);
            bool wasNew = false;
            opd2515_awdl::AwdlPeerEntry *peer = nullptr;
            {
                AwdlStateGuard guard;
                peer = gWifi.awdl.onRxActionBody(
                    frm + opd2515_awdl::kAwdl80211MgmtHdr,
                    frmAvail - opd2515_awdl::kAwdl80211MgmtHdr,
                    frm + 10u, frm + 16u, rssiDbm, freqMhz, rxTsf64, wifiNowMs(),
                    &gWifi.awdlParsedTmp, &wasNew);
            }
            if (peer && gWifi.awdlParsedTmp.subtype == opd2515_awdl::kAwdlSubtypeMif) {
                gWifi.awdlMifs.keep(static_cast<uint32_t>(peer - gWifi.awdl.peers), peer->mac,
                                    frm + opd2515_awdl::kAwdl80211MgmtHdr, frmAvail - opd2515_awdl::kAwdl80211MgmtHdr);
            }
            if (peer && (wasNew || gWifi.awdlRxLogged < 8u)) {
                gWifi.awdlRxLogged++;
                const auto &pa = gWifi.awdlParsedTmp;
                sm8845_usbcon_printf(
                    "[awdl] RX %s%s peer=%02x:%02x:%02x:%02x:%02x:%02x freq=%u rssi=%d mch=%u seq0=%u/%u top=%02x:%02x:%02x:%02x:%02x:%02x(m=%u) phyT=0x%x rxTsf=%llu tlvs=%u\r\n",
                    pa.subtype == opd2515_awdl::kAwdlSubtypePsf ? "PSF" :
                    (pa.subtype == opd2515_awdl::kAwdlSubtypeMif ? "MIF" : "AF"),
                    wasNew ? " [NEW]" : "",
                    peer->mac[0], peer->mac[1], peer->mac[2], peer->mac[3], peer->mac[4], peer->mac[5],
                    freqMhz, rssiDbm, pa.masterChan, pa.chanSeq[0], pa.chanSeq[8],
                    pa.topMaster[0], pa.topMaster[1], pa.topMaster[2],
                    pa.topMaster[3], pa.topMaster[4], pa.topMaster[5],
                    pa.topMasterMetric, pa.phyTxTime, (unsigned long long)rxTsf64, pa.tlvCount);
                if (gWifi.awdlRxLogged <= 2u && frmAvail > opd2515_awdl::kAwdl80211MgmtHdr) {
                    uint32_t bodyLen = frmAvail - opd2515_awdl::kAwdl80211MgmtHdr;
                    uint32_t show = bodyLen < 64u ? bodyLen : 64u;
                    const uint8_t *bp = frm + opd2515_awdl::kAwdl80211MgmtHdr;
                    sm8845_usbcon_printf("[awdl]  raw(%uB):", bodyLen);
                    for (uint32_t i = 0; i < show; ++i) sm8845_usbcon_printf(" %02x", bp[i]);
                    sm8845_usbcon_printf("\r\n");
                }
            }
            // Forward intact Action Frame body to Opd2515WifiAwdl.cpp -> wifip2pd IOUC 64 KiB event pipe
            if (peer && gWifi.awdlEvents && gWifi.awdlEvents->on_action_rx &&
                frmAvail > opd2515_awdl::kAwdl80211MgmtHdr) {
                opd_awdl_action_meta meta = {};
                memcpy(meta.src_mac, frm + 10u, 6u);
                memcpy(meta.bssid, frm + 16u, 6u);
                meta.rssi_dbm = static_cast<int8_t>(rssiDbm < -127 ? -127 : (rssiDbm > -1 ? -1 : rssiDbm));
                meta.subtype  = gWifi.awdlParsedTmp.subtype;
                meta.freq_mhz = static_cast<uint16_t>(freqMhz ? freqMhz : gWifi.awdlFreqMhz);
                meta.rx_ts_us = rxTsf64;
                gWifi.awdlEvents->on_action_rx(
                    &meta,
                    frm + opd2515_awdl::kAwdl80211MgmtHdr,
                    frmAvail - opd2515_awdl::kAwdl80211MgmtHdr);
            }
            if (peer && freqMhz == gWifi.awdlFreqMhz) {
                // Peer (e.g. Host Mac) is RIGHT NOW awake in its AW on our channel — reply with MIF immediately!
                gWifi.awdlHeard |= WifiCtrlState::kAwdlHeardAny;
                if (rssiDbm >= opd2515_awdl::kAwdlHwWeakDbm) gWifi.awdlHeard |= WifiCtrlState::kAwdlHeardNear;
            }
            if (peer && wasNew) {
                opd2515_wifi_awdl_ensure_peer_hw(peer->mac);
                if (gWifi.awdlEvents && gWifi.awdlEvents->on_state_changed) {
                    opd2515_wifi_awdl_status_get(&gWifi.awdlStatusTmp);
                    gWifi.awdlEvents->on_state_changed(&gWifi.awdlStatusTmp);
                    gWifi.awdlLastStateNotifyMs = wifiNowMs();
                }
            }
            return;
        }
        // Handle IEEE 802.11 Block Ack (Category 3) and 802.11w SA Query (Category 8), both cleartext and PMF Protected
        const uint32_t actOff = (frm[1] & 0x40u) ? 32u : 24u;
        if (frmAvail >= actOff + 6u && frm[actOff] == 0x03u) {
            wifiHandleBlockAckAction(frm, frmAvail);
            return;
        }
        if (frmAvail >= actOff + 4u && frm[actOff] == 0x08u) {
            wifiHandleSaQueryAction(frm, frmAvail);
            return;
        }
        gWifi.awdlActionRxOther++;
        if (gWifi.awdlOtherActLogged < 8u && frmAvail >= opd2515_awdl::kAwdl80211MgmtHdr + 2u) {
            gWifi.awdlOtherActLogged++;
            uint8_t cat = frm[opd2515_awdl::kAwdl80211MgmtHdr];
            uint8_t act = frm[opd2515_awdl::kAwdl80211MgmtHdr + 1u];
            sm8845_usbcon_printf(
                "[awdl] OTHER ACT #%u cat=0x%02x act=0x%02x freq=%u len=%u sa=%02x:%02x:%02x:%02x:%02x:%02x\r\n",
                gWifi.awdlOtherActLogged, cat, act, freqMhz, frmAvail,
                frm[10], frm[11], frm[12], frm[13], frm[14], frm[15]);
        }
        return;
    }

    // Beacon (0x80) & Probe Response (0x50) -> update BSS cache
    if (subtype != 0x80u && subtype != 0x50u) { gWifi.mgmtDropOther++; return; }
    if (frmAvail < 36u) { gWifi.mgmtDropShort++; return; }

    const uint8_t *bssid = frm + 16u;
    uint16_t beaconInt = rdLe16(frm + 32u);
    uint16_t capInfo   = rdLe16(frm + 34u);
    uint8_t  sec       = (capInfo & 0x0010u) ? 1u : 0u;
    uint8_t  ssid[32]  = {};
    uint8_t  ssidLen   = 0u;

    const uint8_t *ies = frm + 36u;
    const uint32_t iesLen = frmAvail - 36u;

    uint32_t ieOff = 0u;
    while (ieOff + 2u <= iesLen) {
        uint8_t id = ies[ieOff];
        uint8_t il = ies[ieOff + 1u];
        ieOff += 2u;
        if (ieOff + il > iesLen) break;
        if (id == 0u && il <= 32u) {
            if (!opd2515_a80211::isAllZeroSsid(ies + ieOff, il)) {
                memcpy(ssid, ies + ieOff, il);
                ssidLen = il;
            }
        } else if (id == 48u) {
            sec |= 4u;
            for (uint8_t k = 0; k + 4u <= il; ++k) {
                if (ies[ieOff + k] == 0x00u && ies[ieOff + k + 1u] == 0x0fu &&
                    ies[ieOff + k + 2u] == 0xacu && ies[ieOff + k + 3u] == 0x08u) {
                    sec |= 8u;
                }
            }
        } else if (id == 221u && il >= 4u &&
                   ies[ieOff] == 0x00u && ies[ieOff + 1u] == 0x50u &&
                   ies[ieOff + 2u] == 0xf2u && ies[ieOff + 3u] == 0x01u) {
            sec |= 2u;
        }
        ieOff += il;
    }

    const opd2515_a80211::BssChannelInfo chInfo =
        opd2515_a80211::resolveBssChannelFromIes(ies, iesLen, freqMhz);
    if (chInfo.offChannelBleed) gWifi.mgmtOffChanBleed++;

    int16_t rssi = static_cast<int16_t>(static_cast<int32_t>(snr) - 96);
    if (rssi > -10) rssi = -10;
    if (rssi < -105) rssi = -105;

    uint64_t nowMs = wifiNowMs();
    if (!gWifi.lock) wifiEnsureLocks();
    if (gWifi.lock) IOLockLock(gWifi.lock);
    if (!gWifi.aps) {
        if (gWifi.lock) IOLockUnlock(gWifi.lock);
        return;
    }
    int slot = -1;
    for (uint32_t i = 0; i < gWifi.numAps; ++i) {
        if (memcmp(gWifi.aps[i].bssid, bssid, 6u) == 0) { slot = static_cast<int>(i); break; }
    }
    if (slot < 0) {
        if (gWifi.numAps < opd2515_a80211::kBssCacheMax) {
            slot = static_cast<int>(gWifi.numAps++);
        } else {
            const uint8_t *pin = (gWifi.staState >= OPD_STA_AUTH) ? gWifi.connBssid : nullptr;
            slot = static_cast<int>(opd2515_a80211::selectBssEvictionSlot(
                gWifi.aps, opd2515_a80211::kBssCacheMax, pin, nowMs));
        }
        memset(&gWifi.aps[slot], 0, sizeof(Opd2515WifiBss));
        memcpy(gWifi.aps[slot].bssid, bssid, 6u);
        gWifi.aps[slot].rssiDbm = -105;
    }
    Opd2515WifiBss &ap = gWifi.aps[slot];
    const opd2515_a80211::BssCacheUpdateDecision upd =
        opd2515_a80211::evaluateBssCacheUpdate(ap.freqMhz, ap.lastSeenMs, ap.ieLen, chInfo, nowMs);
    if (ssidLen > 0u && (!upd.suppressedBleed || ap.ssidLen == 0u)) {
        memcpy(ap.ssid, ssid, ssidLen);
        ap.ssidLen = ssidLen;
    }
    if (upd.acceptFreq) {
        ap.freqMhz = chInfo.primaryFreqMhz;
        if (chInfo.primaryChan) ap.channel = chInfo.primaryChan;
    }
    if (upd.acceptRssi) {
        ap.rssiDbm    = rssi;
        ap.beaconInt  = beaconInt ? beaconInt : 100u;
        ap.caps       = capInfo;
        ap.lastSeenMs = nowMs;
    }
    if (!upd.suppressedBleed || ap.secFlags == 0u) ap.secFlags |= sec;
    gWifi.scanRefresh.noteBss();
    uint32_t rawIeLen = opd2515_a80211::trimIeToBoundary(ies, iesLen, sizeof(ap.ie));
    // Never let a hidden Beacon (empty SSID) clobber a Probe Response IE blob that already carries the real SSID.
    const bool keepProbeIe = (ap.ssidLen > 0u && ssidLen == 0u && ap.ieLen > 0u);
    if (upd.acceptIe && rawIeLen > 0u && !keepProbeIe &&
        (upd.channelChanged || subtype == 0x50u || ap.ieLen == 0u || rawIeLen >= ap.ieLen)) {
        memcpy(ap.ie, ies, rawIeLen);
        ap.ieLen = static_cast<uint16_t>(rawIeLen);
    }
    if (!chInfo.offChannelBleed && gWifi.staState == OPD_STA_UP && memcmp(bssid, gWifi.connBssid, 6u) == 0) {
        gWifi.connRssiDbm = rssi;
        wifiLinkHeard("beacon or probe response");
    }
    if (gWifi.lock) IOLockUnlock(gWifi.lock);
}

__attribute__((noinline))
void wifiLogServiceAvailable(const uint8_t *tlvs, uint32_t tlvLen) {
    // Verified from save_ext_service_bitmap_tlv @ 0xf3ca0 & is_service_enabled_tlv @ 0xe8614:
    //   TLV[0] +0x04 = svcOff (128), +0x08..+0x17 = wire bits 128..255 (4 words)
    //   TLV[1] (tag 0x0010 ARRAY_UINT32) = wire bits 256..511 (ext2[0..7])
    //   target_if_mgmt_rx_srng_update_support checks internal idx 325 -> wire bit 420 = (ext2[5] >> 4) & 1!
    if (tlvLen < 0x18u) return;
    uint32_t svcOff = rdLe32(tlvs + 0x04u);
    uint32_t w0 = rdLe32(tlvs + 0x08u);
    uint32_t w1 = rdLe32(tlvs + 0x0cu);
    uint32_t w2 = rdLe32(tlvs + 0x10u);
    uint32_t w3 = rdLe32(tlvs + 0x14u);
    uint32_t ext2[8] = {};
    uint32_t len0 = rdLe32(tlvs) & 0xffffu;
    uint32_t extOff = 4u + ((len0 + 3u) & ~3u);
    uint32_t extWords = 0u;
    if (extOff + 4u <= tlvLen) {
        uint32_t eh = rdLe32(tlvs + extOff);
        if ((eh >> 16) == kTlvArrayUint32) {
            extWords = (eh & 0xffffu) / 4u;
            uint32_t nCopy = extWords < 8u ? extWords : 8u;
            for (uint32_t i = 0; i < nCopy; ++i) {
                if (extOff + 4u + (i + 1u) * 4u <= tlvLen) {
                    ext2[i] = rdLe32(tlvs + extOff + 4u + i * 4u);
                }
            }
        }
    }
    gWifi.widthNotify = extWords > (kWmiServiceWidthNotify - 256u) / 32u &&
                        ((ext2[(kWmiServiceWidthNotify - 256u) / 32u] >> (kWmiServiceWidthNotify % 32u)) & 1u) != 0u;
    uint32_t bit420 = (extWords > 5u) ? ((ext2[5] >> 4) & 1u) : 0u;
    sm8845_usbcon_printf("[wifi] WMI SERVICE_AVAIL: off=%u base(128..255)=%08x %08x %08x %08x extW=%u bit420(mgmt_srng)=%u\r\n",
                         svcOff, w0, w1, w2, w3, extWords, bit420);
    if (extWords > 0u) {
        sm8845_usbcon_printf("[wifi] WMI SERVICE_AVAIL ext2(256..511)=%08x %08x %08x %08x %08x %08x %08x %08x\r\n",
                             ext2[0], ext2[1], ext2[2], ext2[3], ext2[4], ext2[5], ext2[6], ext2[7]);
    }
}

__attribute__((noinline))
void wifiDumpServiceReadyExt(const uint8_t *tlvs, uint32_t tlvLen) {
    // Verified from extract_service_ready_ext_tlv @ 0xf774c:
    //   TLV[0] (tag 0x1ac, 80B): +0x04 conc_scan_cfg, +0x08 fw_cfg, +0x34 he_cap_info, +0x3c max_bssid_rx_filters
    //   TLV[2] ARRAY_STRUC (16B/elem) = hw_mode_caps, TLV[3] ARRAY_STRUC (240B/elem) = mac_phy_caps
    if (tlvLen < 0x40u) return;
    uint32_t heCap = rdLe32(tlvs + 0x34u);
    uint32_t numHwModes = 0u, numMacPhy = 0u, numRegCap = 0u;
    uint32_t off = 0u, tlvIdx = 0u;
    while (off + 4u <= tlvLen && tlvIdx < 8u) {
        uint32_t h = rdLe32(tlvs + off);
        uint16_t tag = static_cast<uint16_t>(h >> 16);
        uint16_t len = static_cast<uint16_t>(h & 0xffffu);
        off += 4u;
        if (off + len > tlvLen) break;
        if (tlvIdx == 2u && tag == kTlvArrayStruc) numHwModes = len / 16u;
        else if (tlvIdx == 3u && tag == kTlvArrayStruc) numMacPhy = len / 240u;
        else if (tlvIdx == 5u && tag == kTlvArrayStruc) numRegCap = len / 44u;
        off += (len + 3u) & ~3u;
        tlvIdx++;
    }
    sm8845_usbcon_printf("[wifi] WMI SERVICE_READY_EXT len=%u heCap=0x%08x hwModes=%u macPhy=%u regCap=%u\r\n",
                         tlvLen, heCap, numHwModes, numMacPhy, numRegCap);
}

__attribute__((noinline))
void wifiDumpRegChanListCc(const char *tag) {
    const RegChanListCcSummary &s = gWifi.lastRegCc;
    if (!s.valid) {
        sm8845_usbcon_printf("[wifi] REG_CHAN_LIST_CC [%s]: none cached\r\n", tag);
        return;
    }
    sm8845_usbcon_printf("[wifi] REG_CHAN_LIST_CC [%s]: cc='%s' st=%u phy=%u dfs=%u dom=0x%x rules(2g=%u 5g=%u) len=%u\r\n",
                         tag, s.alpha2, s.statusCode, s.phyId, s.dfsRegion, s.domainCode,
                         s.num2gRules, s.num5gRules, gWifi.lastRegCcLen);
    // Verified from extract_reg_chan_list_update_event_tlv @ 0xf924c:
    //   TLV[1] ARRAY_STRUC of 16B entries (4B TLV hdr + 12B payload):
    //   +4: u16 start_freq, +6: u16 end_freq, +8: u16 max_bw, +10: u8 reg_pwr, +11: u8 ant_gain, +12: u16 flags
    uint32_t off = 4u + (((rdLe32(gWifi.lastRegCcRaw) & 0xffffu) + 3u) & ~3u);
    uint32_t shown = 0u;
    while (off + 4u <= gWifi.lastRegCcLen && shown < 6u) {
        uint32_t h = rdLe32(gWifi.lastRegCcRaw + off);
        uint16_t tagId = static_cast<uint16_t>(h >> 16);
        uint16_t len   = static_cast<uint16_t>(h & 0xffffu);
        off += 4u;
        if (off + len > gWifi.lastRegCcLen) break;
        if (tagId == kTlvArrayStruc && len >= 16u) {
            uint32_t pos = off;
            while (pos + 16u <= off + len && shown < 6u) {
                uint32_t eh = rdLe32(gWifi.lastRegCcRaw + pos);
                uint16_t el = static_cast<uint16_t>(eh & 0xffffu);
                if (el < 12u || pos + 4u + el > off + len) break;
                uint16_t fStart = rdLe16(gWifi.lastRegCcRaw + pos + 4u);
                uint16_t fEnd   = rdLe16(gWifi.lastRegCcRaw + pos + 6u);
                uint16_t maxBw  = rdLe16(gWifi.lastRegCcRaw + pos + 8u);
                uint8_t  regPwr = gWifi.lastRegCcRaw[pos + 10u];
                uint8_t  antG   = gWifi.lastRegCcRaw[pos + 11u];
                uint16_t flags  = rdLe16(gWifi.lastRegCcRaw + pos + 12u);
                sm8845_usbcon_printf("[wifi]   regRule[%u]: %u..%u MHz bw=%u pwr=%u ant=%u flags=0x%x\r\n",
                                     shown, fStart, fEnd, maxBw, regPwr, antG, flags);
                shown++;
                pos += 4u + ((el + 3u) & ~3u);
            }
        }
        off += (len + 3u) & ~3u;
    }
}

__attribute__((noinline))
void wifiDumpDiagRaw(const uint8_t *tlvs, uint32_t tlvLen) {
    // Verified from diag_fw_handler @ 0x45de94 + 55,188 stock records in raw_trace.bin:
    // 0x0001d011 is WMI_DIAG_EVENTID (TLV 0x0011 ARRAY_BYTE raw FW diag stream, 44B preamble + 0x07 records).
    if (tlvLen < 4u) return;
    uint32_t hdr = rdLe32(tlvs);
    uint16_t tag = static_cast<uint16_t>(hdr >> 16);
    uint16_t arrLen = static_cast<uint16_t>(hdr & 0xffffu);
    if (tag != kTlvArrayByte || 4u + arrLen > tlvLen) {
        sm8845_usbcon_printf("[wifi] WMI DIAG_EVENT (0x1d011) bad hdr=%08x tlvLen=%u\r\n", hdr, tlvLen);
        return;
    }
    const uint8_t *p = tlvs + 4u;
    if (arrLen >= 44u && rdLe32(p + 24u) == 0x00001e46u) {
        uint32_t fwVer = rdLe32(p + 12u);
        uint32_t tsLo  = rdLe32(p + 36u);
        uint32_t tsHi  = rdLe32(p + 40u);
        sm8845_usbcon_printf("[wifi] WMI DIAG_EVENT (0x1d011) arrLen=%u ver=%u(0x%08x) ts=0x%x%08x\r\n",
                             arrLen, fwVer, fwVer, tsHi, tsLo);
        uint32_t pos = 44u, rec = 0u;
        while (pos + 12u <= arrLen && rec < 64u) {
            uint32_t rw0 = rdLe32(p + pos);
            if ((rw0 >> 24) != 0x07u) break;
            uint32_t dt  = rdLe32(p + pos + 4u);
            uint32_t rw2 = rdLe32(p + pos + 8u);
            uint32_t argB = rw2 & 0xffu;
            if ((argB & 3u) != 0u || pos + 12u + argB > arrLen) break;
            uint32_t id = rw2 >> 16;
            uint32_t b1 = (rw2 >> 8) & 0xffu;
            uint32_t nArgs = argB / 4u;
            sm8845_usbcon_printf("[wifi]   fw[%u] +%u id=%u b1=%02x", rec, dt, id, b1);
            uint32_t showArgs = nArgs < 12u ? nArgs : 12u;
            for (uint32_t a = 0u; a < showArgs; ++a) {
                sm8845_usbcon_printf(" %x", rdLe32(p + pos + 12u + a * 4u));
            }
            sm8845_usbcon_printf("\r\n");
            pos += 12u + argB;
            rec++;
        }
        return;
    }
    uint32_t nWords = (arrLen / 4u) < 16u ? (arrLen / 4u) : 16u;
    sm8845_usbcon_printf("[wifi] WMI DIAG_EVENT (0x1d011) arrLen=%u words:", arrLen);
    for (uint32_t i = 0; i < nWords; ++i) {
        sm8845_usbcon_printf(" %08x", rdLe32(p + i * 4u));
    }
    sm8845_usbcon_printf("\r\n");
}

__attribute__((noinline))
void wifiDumpDiagContainer(const uint8_t *tlvs, uint32_t tlvLen) {
    uint32_t cur = 0u;
    uint32_t idx = 0u;
    WmiDiagEntry e = {};
    sm8845_usbcon_printf("[wifi] WMI DIAG_DATA_CONTAINER len=%u:\r\n", tlvLen);
    while (idx < 8u && parseWmiDiagContainerNext(tlvs, tlvLen, cur, &e)) {
        uint32_t show = e.payloadLen < 24u ? e.payloadLen : 24u;
        sm8845_usbcon_printf("[wifi]   diag[%u] type=%u len=%u m=%08x/%08x:",
                             idx, e.type, e.payloadLen, e.meta0, e.meta1);
        for (uint32_t i = 0; i < show; ++i) sm8845_usbcon_printf(" %02x", e.payload[i]);
        // Print any readable ASCII run inside payload (FW assert/dbglog strings)
        bool hasText = false;
        for (uint32_t i = 0; i < e.payloadLen; ++i) {
            if (e.payload[i] >= 0x20u && e.payload[i] <= 0x7eu) { hasText = true; break; }
        }
        if (hasText && e.payloadLen >= 4u) {
            uint32_t tlen = e.payloadLen < 64u ? e.payloadLen : 64u;
            sm8845_usbcon_printf(" | ");
            for (uint32_t i = 0; i < tlen; ++i) {
                char c = static_cast<char>(e.payload[i]);
                sm8845_usbcon_printf("%c", (c >= 0x20 && c <= 0x7e) ? c : '.');
            }
        }
        sm8845_usbcon_printf("\r\n");
        idx++;
    }
}

__attribute__((noinline))
void wifiDumpUpdateStats(const uint8_t *tlvs, uint32_t tlvLen) {
    // Verified from extract_pdev_stats_tlv @ 0x4391c4:
    //   TLV[0]: fixed_param (+0x04 stats_id, +0x08 num_pdev, +0x0c num_vdev, +0x10 num_peer, +0x20 pdev_id)
    //   Followed by data/pdev_stats TLVs where each wmi_pdev_stats entry is 0xf0 (240) bytes.
    if (tlvLen < 0x24u) {
        sm8845_usbcon_printf("[wifi] WMI UPDATE_STATS short len=%u\r\n", tlvLen);
        return;
    }
    uint32_t statsId = rdLe32(tlvs + 0x04u);
    uint32_t nPdev   = rdLe32(tlvs + 0x08u);
    uint32_t nVdev   = rdLe32(tlvs + 0x0cu);
    uint32_t nPeer   = rdLe32(tlvs + 0x10u);
    uint32_t nChan   = rdLe32(tlvs + 0x18u);
    sm8845_usbcon_printf("[wifi] WMI UPDATE_STATS len=%u id=0x%x n(pdev=%u vdev=%u peer=%u chan=%u)\r\n",
                         tlvLen, statsId, nPdev, nVdev, nPeer, nChan);
    uint32_t off = 0u, tlvIdx = 0u;
    const uint8_t *pdevBase = nullptr;
    while (off + 4u <= tlvLen && tlvIdx < 8u) {
        uint32_t h = rdLe32(tlvs + off);
        uint16_t tag = static_cast<uint16_t>(h >> 16);
        uint16_t len = static_cast<uint16_t>(h & 0xffffu);
        off += 4u;
        if (off + len > tlvLen) break;
        if (tlvIdx >= 1u && len >= 0xf0u && !pdevBase && nPdev > 0u) {
            // Check whether entries are raw 240B structs (ARRAY_BYTE/ARRAY_FIXED_STRUC) or wrapped with 4B TLV hdr
            if (tag == kTlvArrayStruc && len >= 0xf4u) pdevBase = tlvs + off + 4u;
            else pdevBase = tlvs + off;
        }
        sm8845_usbcon_printf("[wifi]   statsTLV[%u] tag=0x%04x len=%u\r\n", tlvIdx, tag, len);
        off += (len + 3u) & ~3u;
        tlvIdx++;
    }
    if (pdevBase) {
        int32_t nf      = static_cast<int32_t>(rdLe32(pdevBase + 0x00u));
        uint32_t txFrm  = rdLe32(pdevBase + 0x04u);
        uint32_t rxFrm  = rdLe32(pdevBase + 0x08u);
        uint32_t rxClr  = rdLe32(pdevBase + 0x0cu);
        uint32_t cyc    = rdLe32(pdevBase + 0x10u);
        uint32_t phyErr = rdLe32(pdevBase + 0x14u);
        uint32_t txPwr  = rdLe32(pdevBase + 0x18u);
        sm8845_usbcon_printf("[wifi]   PDEV_BASE: nf=%d dBm txFrm=%u rxFrm=%u rxClr=%u cyc=%u phyErr=%u txPwr=%u\r\n",
                             nf, txFrm, rxFrm, rxClr, cyc, phyErr, txPwr);
        sm8845_usbcon_printf("[wifi]   PDEV_TX: compQ=%u compD=%u msduQ=%u mpduQ=%u locQ=%u locF=%u hwQ=%u hwR=%u abort=%u retry=%u to=%u rst=%u\r\n",
                             rdLe32(pdevBase + 0x1cu), rdLe32(pdevBase + 0x20u),
                             rdLe32(pdevBase + 0x24u), rdLe32(pdevBase + 0x28u),
                             rdLe32(pdevBase + 0x30u), rdLe32(pdevBase + 0x34u),
                             rdLe32(pdevBase + 0x38u), rdLe32(pdevBase + 0x3cu),
                             rdLe32(pdevBase + 0x48u), rdLe32(pdevBase + 0x64u),
                             rdLe32(pdevBase + 0x68u), rdLe32(pdevBase + 0x6cu));
        sm8845_usbcon_printf("[wifi]   PDEV_RX: statRcv=%u r0=%u r1=%u r2=%u httMsdu=%u httMpdu=%u locMsdu=%u locMpdu=%u phyErrs=%u phyDrop=%u mpduErr=%u\r\n",
                             rdLe32(pdevBase + 0xacu), rdLe32(pdevBase + 0xb0u),
                             rdLe32(pdevBase + 0xb4u), rdLe32(pdevBase + 0xb8u),
                             rdLe32(pdevBase + 0xc0u), rdLe32(pdevBase + 0xc4u),
                             rdLe32(pdevBase + 0xc8u), rdLe32(pdevBase + 0xccu),
                             rdLe32(pdevBase + 0xd4u), rdLe32(pdevBase + 0xd8u),
                             rdLe32(pdevBase + 0xdcu));
    }
    __atomic_fetch_add(&gWifi.statsEvtSeq, 1u, __ATOMIC_RELEASE);
}

void wmiProcessOneEvent(bool verboseEvents) {
    uint8_t ep = 0xffu;
    uint8_t *buf = gWifi.wmiEvtBuf;
    uint32_t n = htcPollOne(&ep, buf, sizeof(gWifi.wmiEvtBuf));
    if (n >= 2u && ep == 0u) {
        const uint16_t msg = rdLe16(buf);
        if (msg == kHtcMsgSuspendComplete || msg == kHtcMsgSuspendNack) {
            gWifiWowRaw = n >= 4u ? rdLe32(buf) : msg;
            gWifiWowAck = msg;
        }
        return;
    }
    if (n < 4u) return;
    if (ep != gWifi.wmiEp) return;

    uint32_t evtId = rdLe32(buf) & kWmiEvtIdMask;
    const uint8_t *tlvs = buf + 4u;
    uint32_t tlvLen = n - 4u;

    if (evtId == kWmiEvtServiceReady) {
        parseServiceReadyEvent(tlvs, tlvLen);
    } else if (evtId == kWmiEvtServiceAvailable) {
        wifiLogServiceAvailable(tlvs, tlvLen);
    } else if (evtId == kWmiEvtServiceReadyExt) {
        wifiDumpServiceReadyExt(tlvs, tlvLen);
    } else if (evtId == kWmiEvtServiceReadyExt2) {
        uint32_t t0 = (tlvLen >= 4u) ? rdLe32(tlvs + 0x00u) : 0u;
        uint32_t w1 = (tlvLen >= 8u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t w4 = (tlvLen >= 0x14u) ? rdLe32(tlvs + 0x10u) : 0u;
        uint32_t w5 = (tlvLen >= 0x18u) ? rdLe32(tlvs + 0x14u) : 0u;
        uint32_t w8 = (tlvLen >= 0x24u) ? rdLe32(tlvs + 0x20u) : 0u;
        sm8845_usbcon_printf(
            "[wifi] WMI SERVICE_READY_EXT2 (0x4022): len=%u tlv0=0x%08x w04=0x%08x w10=0x%08x w14=0x%08x w20=0x%08x\r\n",
            tlvLen, t0, w1, w4, w5, w8);
    } else if (evtId == kWmiEvtPdevResume) {
        gWifiResumeUp = gWifiResumeUp + 1u;
    } else if (evtId == kWmiEvtWowWakeupHost) {
        gWifiWowUp = gWifiWowUp + 1u;
        sm8845_usbcon_printf("[wifi] wow event: len=%u %08x %08x %08x %08x %08x\r\n", tlvLen,
                             tlvLen >= 4u ? rdLe32(tlvs) : 0u, tlvLen >= 8u ? rdLe32(tlvs + 4u) : 0u,
                             tlvLen >= 12u ? rdLe32(tlvs + 8u) : 0u, tlvLen >= 16u ? rdLe32(tlvs + 12u) : 0u,
                             tlvLen >= 20u ? rdLe32(tlvs + 16u) : 0u);
    } else if (evtId == kWmiEvtPdevTemp) {
        int32_t degC = (tlvLen >= 8u) ? static_cast<int32_t>(rdLe32(tlvs + 4u)) : 0;
        sm8845_usbcon_printf("[wifi] WMI PDEV_TEMP: %d C (raw=0x%08x len=%u)\r\n",
                             degC, (tlvLen >= 8u) ? rdLe32(tlvs + 4u) : 0u, tlvLen);
        __atomic_fetch_add(&gWifi.tempEvtSeq, 1u, __ATOMIC_RELEASE);
    } else if (evtId == kWmiEvtUpdateStats) {
        wifiDumpUpdateStats(tlvs, tlvLen);
    } else if (evtId == kWmiEvtRegChanListCc || evtId == kWmiEvtRegChanListCcExt) {
        const bool isExt = (evtId == kWmiEvtRegChanListCcExt);
        gWifi.lastRegCc = parseRegChanListCcEvent(tlvs, tlvLen, isExt);
        gWifi.lastRegCcLen = tlvLen < sizeof(gWifi.lastRegCcRaw) ? tlvLen : sizeof(gWifi.lastRegCcRaw);
        memcpy(gWifi.lastRegCcRaw, tlvs, gWifi.lastRegCcLen);
        wifiDumpRegChanListCc(isExt ? "evt_ext" : "evt");
        if (isExt && gWifi.lastRegCc.valid) {
            const auto &r = gWifi.lastRegCc;
            sm8845_usbcon_printf(
                "[wifi] WMI REG_CC_EXT (0x3a003): alpha2=%s len=%u 2g=%u 5g=%u 6g_ap=(%u,%u,%u) 6g_cli=(%u,%u,%u)\r\n",
                r.alpha2, tlvLen, r.num2gRules, r.num5gRules,
                r.num6gAp[0], r.num6gAp[1], r.num6gAp[2],
                r.num6gClient[0], r.num6gClient[1], r.num6gClient[2]);
        }
    } else if (evtId == kWmiEvtDiagDataContainer || evtId == kWmiEvtDiagEvent) {
        uint32_t q = __atomic_load_n(&gWifi.diagDumpQuota, __ATOMIC_ACQUIRE);
        if (q > 0u) {
            __atomic_store_n(&gWifi.diagDumpQuota, q - 1u, __ATOMIC_RELEASE);
            if (evtId == kWmiEvtDiagDataContainer) wifiDumpDiagContainer(tlvs, tlvLen);
            else wifiDumpDiagRaw(tlvs, tlvLen);
            if (q == 1u && __atomic_exchange_n(&gWifi.diagAutoDisable, false, __ATOMIC_ACQ_REL)) {
                __atomic_store_n(&gWifi.pendDbglogOff, true, __ATOMIC_RELEASE);
            }
        }
        // Still record counter in unkEvts bucket so `status` keeps showing total diag count
        gWifi.wmiUnknownEvtCount++;
        gWifi.wmiDiagEvtCount++;
        bool found = false;
        for (uint32_t i = 0; i < gWifi.numUnkEvts; ++i) {
            if (gWifi.unkEvts[i].evtId == evtId) {
                gWifi.unkEvts[i].count++;
                gWifi.unkEvts[i].lastLen = tlvLen;
                found = true;
                break;
            }
        }
        if (!found && gWifi.numUnkEvts < 12u) {
            auto &u = gWifi.unkEvts[gWifi.numUnkEvts++];
            u.evtId = evtId; u.count = 1u; u.lastLen = tlvLen;
            u.w0 = (tlvLen >= 4u) ? rdLe32(tlvs) : 0u;
        }
    } else if (evtId == kWmiEvtReady) {
        parseReadyEvent(tlvs, tlvLen);
    } else if (evtId == kWmiEvtMgmtRx) {
        parseMgmtRxEvent(tlvs, tlvLen);
    } else if (evtId == kWmiEvtMgmtSrngReap) {
        gWifi.mgmtRxSrngReapEvts++;
        if (gWifi.mgmtRxSrngReapEvts <= 3u || gWifi.traceEvents) {
            uint32_t w0 = (tlvLen >= 4u) ? rdLe32(tlvs + 0u) : 0u;
            uint32_t w1 = (tlvLen >= 8u) ? rdLe32(tlvs + 4u) : 0u;
            sm8845_usbcon_printf("[wifi] WMI MGMT_SRNG_REAP (0x700e) #%u len=%u w0=%08x w1=%08x\r\n",
                                 gWifi.mgmtRxSrngReapEvts, tlvLen, w0, w1);
        }
        // Forward-declared below; reaps filled WMI 0x7001 frames from MGMT_RX_SRNG immediately.
        // Handled at end of wmiDrainEvents() as well so no frames ever stall.
    } else if (evtId == kWmiEvtPeerCreateConf) {
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t st = (tlvLen >= 0x14u) ? rdLe32(tlvs + 0x10u) : 0u;
        if (vdevId == 0u) {
            gWifi.peerCreateStatus = st;
            gWifi.gotPeerCreateConf = true;
            sm8845_usbcon_printf("[wifi] WMI PEER_CREATE_CONF status=%u\r\n", st);
        } else if (vdevId == 1u) {
            gWifi.awdlPeerCreateStatus = st;
            gWifi.gotAwdlPeerCreateConf = true;
        }
    } else if (evtId == kWmiEvtPeerAssocConf) {
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t st = (tlvLen >= 0x14u) ? rdLe32(tlvs + 0x10u) : 0u;
        if (vdevId == 0u) {
            gWifi.peerAssocStatus = st;
            gWifi.gotPeerAssocConf = true;
            sm8845_usbcon_printf("[wifi] WMI PEER_ASSOC_CONF status=%u\r\n", st);
        } else if (vdevId == 1u) {
            gWifi.awdlPeerAssocStatus = st;
            gWifi.gotAwdlPeerAssocConf = true;
        }
    } else if (evtId == kWmiEvtPeerDeleteResp) {
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        if (vdevId == 0u) gWifi.gotPeerDeleteResp = true;
        else if (vdevId == 1u) {
            // +0x08 peer MAC. An answer that comes after its wait ended frees that slot and does not end another wait.
            bool late = false;
            for (uint32_t i = 0; tlvLen >= 0x0eu && i < kAwdlHwMaxPeers; ++i) {
                auto &h = gWifi.awdlHwPeers[i];
                if (i == gWifi.awdlHwDeleting || h.state != opd2515_awdl::kAwdlHwStuck ||
                    memcmp(tlvs + 0x08u, h.mac, 6u) != 0) continue;
                h = {};
                late = true;
            }
            if (!late) gWifi.gotAwdlPeerDeleteResp = true;
        }
    } else if (evtId == kWmiEvtPeerStaKickout) {
        // Verified from wma_peer_sta_kickout_event_handler @ 0x389d90: +0x04 MAC(6B), +0x0c reason
        uint32_t reason = (tlvLen >= 0x10u) ? rdLe32(tlvs + 0x0cu) : 0u;
        uint32_t awdlPeer = kAwdlHwMaxPeers;
        if (tlvLen >= 0x0au) {
            for (uint32_t i = 0; i < kAwdlHwMaxPeers; ++i) {
                if (gWifi.awdlHwPeers[i].state != opd2515_awdl::kAwdlHwFree &&
                    memcmp(tlvs + 0x04u, gWifi.awdlHwPeers[i].mac, 6u) == 0) {
                    awdlPeer = i;
                    break;
                }
            }
        }
        if (awdlPeer < kAwdlHwMaxPeers) {
            // The worker rebuilds the peer; doing it here would read further events inside this one.
            auto &h = gWifi.awdlHwPeers[awdlPeer];
            h.kicked = true;
            if (gWifi.lock) {
                IOLockLock(gWifi.lock);
                gWifi.awdlUni.ringStopFor(h.mac, opd2515_awdl::kAwdlRingKickout, wifiNowMs());
                IOLockUnlock(gWifi.lock);
            }
            if (++gWifi.awdlKickoutCount <= 16u) {
                sm8845_usbcon_printf("[awdl] HW peer[%u] %02x:%02x:%02x:%02x:%02x:%02x KICKOUT reason=%u (#%u)\r\n", awdlPeer,
                                     h.mac[0], h.mac[1], h.mac[2], h.mac[3], h.mac[4], h.mac[5], reason, gWifi.awdlKickoutCount);
            }
        } else {
            sm8845_usbcon_printf("[wifi] WMI PEER_STA_KICKOUT (0x6001) reason=%u state=%u\r\n", reason, gWifi.staState);
            if (gWifi.staState == OPD_STA_UP && tlvLen >= 0x0au && memcmp(tlvs + 0x04u, gWifi.connBssid, 6u) == 0) {
                opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_KICKOUT, static_cast<uint16_t>(reason),
                                   gWifi.connFreqMhz, gWifi.connAkm,
                                   static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                                   gWifi.connSsid, gWifi.connSsidLen);
                __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
                if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(static_cast<int>(reason));
            }
        }
    } else if (evtId == kWmiEvtRoam) {
        // Verified from wmi_tlv_attach @ 0x101d98 & extract_roam_event_tlv @ 0x5d3ed8: +0x04 vdev, +0x08 reason
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t reason = (tlvLen >= 0x0cu) ? rdLe32(tlvs + 0x08u) : 0u;
        sm8845_usbcon_printf("[wifi] WMI ROAM_EVENT (0xb001) vdev=%u reason=%u state=%u\r\n",
                             vdevId, reason, gWifi.staState);
        if (vdevId == 0u) gWifi.staTraffic.noteRoam(reason);
        if (gWifi.staState != OPD_STA_UP || vdevId != 0u || !roamMayBeLinkLoss(reason)) return;
        if ((reason & kRoamReasonMask) == kRoamReasonDeauth && gWifi.saQuerySent &&
            __atomic_load_n(&gWifi.saQueryOn, __ATOMIC_ACQUIRE)) {
            // The AP disowned the station and did not answer the firmware's SA Queries. A probe request would not show that:
            // the AP answers one from anybody. +0x14: the 802.11 reason in the AP's frame.
            const uint32_t why = (tlvLen >= 0x18u) ? rdLe32(tlvs + 0x14u) : 0u;
            gWifi.saQueryLost++;
            sm8845_usbcon_printf("[wifi] SA Query: the AP does not answer the firmware (its reason %u): disconnecting\r\n", why);
            __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
            if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(static_cast<int>(why ? why : kRoamReasonDeauth));
            return;
        }
        gWifi.linkCheck.start(wifiNowMs());
    } else if (evtId == kWmiEvtVdevStartResp) {
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t rtype  = (tlvLen >= 0x10u) ? rdLe32(tlvs + 0x0cu) : 0u;
        uint32_t st     = (tlvLen >= 0x14u) ? rdLe32(tlvs + 0x10u) : 0u;
        if (vdevId == 1u) {
            gWifi.awdlVdevStartStatus = st;
            gWifi.gotAwdlVdevStartResp = true;
        } else {
            gWifi.vdevStartStatus = st;
            gWifi.gotVdevStartResp = true;
        }
        sm8845_usbcon_printf("[wifi] WMI VDEV_START_RESP vdev=%u type=%u status=%u\r\n", vdevId, rtype, st);
    } else if (evtId == kWmiEvtVdevStopped) {
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        if (vdevId == 1u) gWifi.gotAwdlVdevStopped = true;
        else gWifi.gotVdevStopped = true;
    } else if (evtId == kWmiEvtVdevDeleteResp) {
        uint32_t vdevId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        if (vdevId == 1u) gWifi.gotAwdlVdevDeleteResp = true;
    } else if (evtId == kWmiEvtVdevInstallKeyComp) {
        gWifi.installKeyStatus = (tlvLen >= 0x1cu) ? rdLe32(tlvs + 0x18u) : 0u;
        gWifi.gotInstallKeyComp = true;
        sm8845_usbcon_printf("[wifi] WMI INSTALL_KEY_COMP status=%u\r\n", gWifi.installKeyStatus);
    } else if (evtId == kWmiEvtVdevTsfReport) {
        uint64_t cntvct = 0u, cntfrq = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
        WmiVdevTsfReport r = parseWmiVdevTsfReport(tlvs, tlvLen);
        gWifi.lastTsfReport = r;
        gWifi.lastTsfCntvct = cntvct;
        gWifi.lastTsfCntfrq = cntfrq;
        __atomic_fetch_add(&gWifi.tsfEvtSeq, 1u, __ATOMIC_RELEASE);
        if (r.valid) {
            if (r.tsfUs != 0u) {
                AwdlStateGuard guard;
                gWifi.awdl.calibrateClock(r.tsfUs, opd2515_awdl::awdlTsfSampleTicks(cntvct, cntfrq, r.qtimer), cntfrq);
            }
            uint64_t cntUs = cntfrq ? ((cntvct / cntfrq) * 1000000ULL + ((cntvct % cntfrq) * 1000000ULL) / cntfrq) : 0u;
            int64_t qdiffUs = static_cast<int64_t>(cntUs) - static_cast<int64_t>(r.qtimer);
            if (gWifi.awdlTsfLogCount < 6u) {
                gWifi.awdlTsfLogCount++;
                sm8845_usbcon_printf(
                    "[wifi] WMI VDEV_TSF_REPORT vdev=%u tsf=%llu us qtimer=%llu us cntUs=%llu(diff=%lld us frq=%llu) gtsf=%u tsfId=%u(%u) mac=%u auto=%u hwOk=%u\r\n",
                    r.vdevId, (unsigned long long)r.tsfUs, (unsigned long long)r.qtimer,
                    (unsigned long long)cntUs, (long long)qdiffUs, (unsigned long long)cntfrq,
                    r.globalTsfLow, r.tsfId, r.tsfIdValid, r.macId, r.isAutoReport, r.hwValid);
            }
        } else {
            sm8845_usbcon_printf("[wifi] WMI VDEV_TSF_REPORT invalid len=%u w0=0x%08x\r\n",
                                 tlvLen, tlvLen >= 4u ? rdLe32(tlvs) : 0u);
        }
    } else if (evtId == kWmiEvtMgmtTxComp) {
        // Verified from wma_mgmt_tx_completion_handler @ 0x38d7b4 & trace seq 907/927/939:
        //   +0x04 = desc_id, +0x08 = status (0=OK), +0x0c = pdev_id
        uint32_t descId = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t st     = (tlvLen >= 0x0cu) ? rdLe32(tlvs + 0x08u) : 0u;
        if (tlvLen >= 0x0cu) opd_wifi_fault_note(WF_MGMT, descId, st);
        if (descId & 0x8000u) {
            const bool resend = gWifi.awdlAddba.report(descId, st, wifiNowMs());
            gWifi.awdlMgmt.note(st, resend);
        } else if (tlvLen >= 0x0cu) {
            wifiLinkTxDone(descId, st);
        }
        if (st != 0u) sm8845_usbcon_printf("[wifi] WMI MGMT_TX_COMP desc=0x%x status=%u\r\n", descId, st);
    } else if (evtId == kWmiEvtMgmtTxBundleComp) {
        // WMI_MGMT_TX_BUNDLE_COMPLETION_EVENTID (0x7007):
        //   TLV 0 (0x0228): num_reports(u32)
        //   TLV 1 (0x0010): desc_ids[num_reports]
        //   TLV 2 (0x0010): status[num_reports]
        uint32_t off = 0u, numRep = 0u;
        const uint8_t *descArr = nullptr, *statArr = nullptr;
        uint32_t descCnt = 0u, statCnt = 0u, arrIdx = 0u;
        while (off + 4u <= tlvLen) {
            uint32_t hdr = rdLe32(tlvs + off);
            uint16_t tag = static_cast<uint16_t>(hdr >> 16);
            uint16_t len = static_cast<uint16_t>(hdr & 0xffffu);
            off += 4u;
            if (off + len > tlvLen) break;
            if (tag == 0x0228u && len >= 4u) {
                numRep = rdLe32(tlvs + off);
            } else if (tag == 0x0010u) {
                if (arrIdx == 0u) { descArr = tlvs + off; descCnt = len / 4u; }
                else if (arrIdx == 1u) { statArr = tlvs + off; statCnt = len / 4u; }
                arrIdx++;
            }
            off += (len + 3u) & ~3u;
        }
        uint32_t n = numRep;
        if (descCnt < n) n = descCnt;
        if (statCnt < n) n = statCnt;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t descId = rdLe32(descArr + i * 4u);
            uint32_t st     = rdLe32(statArr + i * 4u);
            opd_wifi_fault_note(WF_MGMT, descId, st);
            if (descId & 0x8000u) {
                const bool resend = gWifi.awdlAddba.report(descId, st, wifiNowMs());
                gWifi.awdlMgmt.note(st, resend);
                if (st != 0u && gWifi.awdlMgmt.errors <= 16u) {
                    sm8845_usbcon_printf("[wifi] WMI MGMT_TX_BUNDLE_COMP desc=0x%x status=%u\r\n", descId, st);
                }
            } else {
                wifiLinkTxDone(descId, st);
            }
        }
    } else if (evtId == kWmiEvtOffchanDataTxComp) {
        WmiOffchanDataTxComp oc = parseWmiOffchanDataTxComp(tlvs, tlvLen);
        if (oc.valid) {
            uint32_t slot = oc.descId & (kAwdlOffchanBufCount - 1u);
            if (gWifi.awdlOffSlotBusy[slot] && gWifi.awdlOffSlotDescId[slot] == oc.descId) {
                gWifi.awdlOffSlotBusy[slot] = false;
            }
            if (oc.status == 0u) gWifi.awdlOffCompOk++;
            else {
                gWifi.awdlOffCompErr++;
                gWifi.awdlOffLastErr = oc.status;
            }
            if (gWifi.lock) {
                uint64_t cntvct = 0u;
                __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
                IOLockLock(gWifi.lock);
                uint8_t *done[opd2515_awdl::kAwdlAmsduFrames] = {};
                const uint32_t ends = gWifi.awdlUni.report(oc.descId, oc.status == 0u, gWifi.awdl, wifiNowMs(), wifiNowUs(),
                                                           gWifi.awdl.clock.nowTsfUs(cntvct), done);
                IOLockUnlock(gWifi.lock);
                for (uint32_t i = 0u; i < ends; ++i) IOFreeData(done[i], kAwdlRawBufBytes);
            }
        }
    } else if (evtId == kWmiEvtResmgrQuota) {
        if (parseWmiResmgrQuotaEvent(tlvs, tlvLen, &gWifi.awdlQuotaEvt)) gWifi.awdlQuotaEvts++;
    } else if (evtId == kWmiEvtScan) {
        gWifi.scanEventCount++;
        // Verified from extract_vdev_scan_ev_param_tlv @ 0x0f5d7c:
        //   +0x04 event_type, +0x08 reason (7=NONE, 0=COMPLETED), +0x0c channel_freq, +0x14 scan_id, +0x18 vdev_id
        uint32_t evType = (tlvLen >= 0x08u) ? rdLe32(tlvs + 0x04u) : 0u;
        uint32_t reason = (tlvLen >= 0x0cu) ? rdLe32(tlvs + 0x08u) : 0u;
        uint32_t chFreq = (tlvLen >= 0x10u) ? rdLe32(tlvs + 0x0cu) : 0u;
        uint32_t evScanId = (tlvLen >= 0x18u) ? rdLe32(tlvs + 0x14u) : gWifi.activeScanId;
        const uint32_t visitSid = __atomic_load_n(&gWifi.awdlVisitSid, __ATOMIC_ACQUIRE);
        if (visitSid != 0u && tlvLen >= 0x18u && evScanId == visitSid) {
            // A visit of the AWDL channel while parked (wifiAwdlParkTick()), a few each second: counted, not logged.
            if (evType == 0x0008u) { // FOREIGN_CHANNEL
                gWifi.awdlVisitOnChanEvts++;
                __atomic_store_n(&gWifi.awdlVisitOnChan, true, __ATOMIC_RELEASE);
            } else if (evType == 0x0002u || evType == 0x0010u || evType == 0x0020u || evType == 0x0040u) {
                __atomic_store_n(&gWifi.awdlVisitSid, 0u, __ATOMIC_RELEASE); // completed, dequeued, preempted, failed to start
            }
            return;
        }
        if (tlvLen >= 0x1cu && gWifi.scanActive && evScanId == gWifi.activeScanId) {
            const uint32_t vdev = rdLe32(tlvs + 0x18u);
            const auto event = opd_scan_milestone(evType, reason);
            if (event != WF_COUNT && vdev == 0)
                opd_wifi_fault_note(event, gWifi.activeRequestSeq, evScanId, vdev,
                                    evType == 2 || evType == 0x10 ? reason : chFreq);
        }
        if (evType == 0x0001u || evType == 0x0002u || evType == 0x0004u ||
            evType == 0x0008u || evType == 0x0010u || evType == 0x0040u || gWifi.traceEvents) {
            sm8845_usbcon_printf("[wifi] WMI SCAN_EVENT: type=0x%x reason=%u freq=%u MHz (aps=%u mgmt=%u)\r\n",
                                 evType, reason, chFreq, gWifi.numAps, gWifi.mgmtRxCount);
        }
        if (evType == 0x0002u || evType == 0x0010u) {
            if (gWifi.scanActive && (gWifi.activeScanId == 0u || evScanId == gWifi.activeScanId)) {
                IOLockLock(gWifi.lock);
                // Short events may release waiters, but lack a verifiable scan ID.
                const bool success = tlvLen >= 0x18u && evType == 0x0002u && reason == 0u;
                const bool cacheUpdated = gWifi.scanRefresh.finish(evScanId, success);
                gWifi.scanCoverage.finish(success, wifiNowMs());
                IOLockUnlock(gWifi.lock);
                gWifi.scanActive = false;
                gWifi.activeScanId = 0u;
                if (gWifi.staState == OPD_STA_SCANNING) gWifi.staState = OPD_STA_IDLE;
                __atomic_fetch_add(&gWifi.scanDoneSeq, 1u, __ATOMIC_RELEASE);
                if (gWifi.cb.onScanDone) gWifi.cb.onScanDone(cacheUpdated);
            }
        }
    } else {
        gWifi.wmiUnknownEvtCount++;
        uint32_t w0 = (tlvLen >= 4u) ? rdLe32(tlvs + 0u) : 0u;
        uint32_t w1 = (tlvLen >= 8u) ? rdLe32(tlvs + 4u) : 0u;
        uint32_t w2 = (tlvLen >= 12u) ? rdLe32(tlvs + 8u) : 0u;
        bool found = false;
        for (uint32_t i = 0; i < gWifi.numUnkEvts; ++i) {
            if (gWifi.unkEvts[i].evtId == evtId) {
                gWifi.unkEvts[i].count++;
                gWifi.unkEvts[i].lastLen = tlvLen;
                gWifi.unkEvts[i].w0 = w0;
                gWifi.unkEvts[i].w1 = w1;
                gWifi.unkEvts[i].w2 = w2;
                found = true;
                break;
            }
        }
        if (!found && gWifi.numUnkEvts < 12u) {
            auto &u = gWifi.unkEvts[gWifi.numUnkEvts++];
            u.evtId = evtId; u.count = 1u; u.lastLen = tlvLen;
            u.w0 = w0; u.w1 = w1; u.w2 = w2;
        }
        if (verboseEvents || gWifi.traceEvents) {
            sm8845_usbcon_printf("[wifi] WMI EVT 0x%08x len=%u w=%08x %08x %08x\r\n", evtId, tlvLen, w0, w1, w2);
        }
    }
}

__attribute__((noinline))
void wifiReapMgmtRxSrng() {
    if (!gWifi.mgmtRxSrngReady || !gWifi.mgmtRxRingVa || !gWifi.mgmtRxHpVa || !gWifi.mgmtRxTpVa) return;
    wifiCleanInvDcache(gWifi.mgmtRxTpVa, 64u);
    uint32_t tp = *gWifi.mgmtRxTpVa;
    constexpr uint32_t kRingWords = kMgmtRxSrngEntries * 2u; // 256 dwords
    if (ringFaulted()) return;
    if (!validRingOffset(tp, kRingWords, 2u)) {
        reportRingFault(WF_MGMT_RX, 4, RingDma, tp, 0, gWifi.mgmtRxHp, kRingWords, 2u);
        return;
    }
    uint32_t nReap = mgmtRxSrngAvailToReap(gWifi.mgmtRxHp, tp, kRingWords);
    if (nReap == 0u) return;

    uint32_t reaped = 0u;
    while (reaped < nReap) {
        uint32_t oldHp = gWifi.mgmtRxHp;
        uint32_t nextHp = (oldHp + 2u) % kRingWords;
        if (nextHp == tp) break;

        uint32_t rIdx = gWifi.mgmtRxReapIdx;
        uint8_t *rBuf = gWifi.hw.dmaVa + kOffMgmtRxBufs + static_cast<uint64_t>(rIdx) * kMgmtRxBufStride;
        wifiCleanInvDcache(rBuf, kMgmtRxSrngBufSize);

        // Verified from wlan_mgmt_rx_srng_reap_buf @ 0x5f857c..0x5f861c -> wmi_rx_buf_srng:
        //   [0..1] = u16 pkt_len (incl. 4B prefix), [2..3] = pad, [4..pkt_len-1] = standard WMI event packet
        uint16_t pktLen = rdLe16(rBuf);
        if (pktLen >= 8u && pktLen <= kMgmtRxSrngBufSize) {
            uint32_t evtId = rdLe32(rBuf + 4u) & kWmiEvtIdMask;
            if (evtId == kWmiEvtMgmtRx) {
                parseMgmtRxEvent(rBuf + 8u, static_cast<uint32_t>(pktLen - 8u));
            } else if (gWifi.mgmtRxSrngOtherLogged < 4u) {
                gWifi.mgmtRxSrngOtherLogged++;
                sm8845_usbcon_printf("[wifi] MGMT_SRNG unexpected evt=0x%08x pktLen=%u\r\n", evtId, pktLen);
            }
        } else if (gWifi.mgmtRxSrngOtherLogged < 4u) {
            gWifi.mgmtRxSrngOtherLogged++;
            sm8845_usbcon_printf("[wifi] MGMT_SRNG bad pktLen=%u w0=%08x w1=%08x\r\n",
                                 pktLen, rdLe32(rBuf), rdLe32(rBuf + 4u));
        }

        // Replenish descriptor at oldHp using free slot allocIdx (exact stock FIFO ring scheme)
        uint32_t aIdx = gWifi.mgmtRxAllocIdx;
        uint8_t *aBuf = gWifi.hw.dmaVa + kOffMgmtRxBufs + static_cast<uint64_t>(aIdx) * kMgmtRxBufStride;
        uint64_t aIova = gWifi.hw.dmaIova + kOffMgmtRxBufs + static_cast<uint64_t>(aIdx) * kMgmtRxBufStride;
        memset(aBuf, 0, 16u);
        wifiCleanInvDcache(aBuf, kMgmtRxSrngBufSize);
        uint32_t *desc = reinterpret_cast<uint32_t *>(gWifi.mgmtRxRingVa) + oldHp;
        encodeMgmtRxBufDesc(desc, aIova, aIdx);
        wifiCleanInvDcache(desc, 8u);

        gWifi.mgmtRxHp = nextHp;
        gWifi.mgmtRxReapIdx = (rIdx + 1u) & (kMgmtRxSrngEntries - 1u);
        gWifi.mgmtRxAllocIdx = (aIdx + 1u) & (kMgmtRxSrngEntries - 1u);
        gWifi.mgmtRxSrngReapCount++;
        reaped++;
    }
    if (reaped > 0u) {
        *gWifi.mgmtRxHpVa = gWifi.mgmtRxHp;
        wifiCleanInvDcache(gWifi.mgmtRxHpVa, 64u);
    }
}

uint32_t wmiDrainEvents(uint32_t maxBurst, bool verbose) {
    uint32_t drained = 0u;
    for (uint32_t i = 0; i < maxBurst; ++i) {
        uint32_t prev = gWifi.ce2.rxCount;
        wmiProcessOneEvent(verbose);
        if (gWifi.ce2.rxCount == prev) break;
        drained++;
    }
    wifiReapMgmtRxSrng();
    return drained;
}

// ---- Data Path (DP) Ring Init + TX/RX ----
void dpSetupRing(SrngRing &r, bool isDst, uint32_t r0, uint32_t r2, uint32_t shadowIdx,
                 uint32_t ringId, uint32_t nent, uint32_t esz, uint32_t ringOff, uint32_t ptrSlot,
                 uint32_t miscEnableVal = 0x42u) {
    memset(&r, 0, sizeof(r));
    r.isDst         = isDst;
    r.r0            = r0;
    r.r2            = r2;
    r.shadowIdx     = shadowIdx;
    r.ringId        = ringId;
    r.nent          = nent;
    r.esz           = esz;
    r.ringSizeWords = nent * esz;
    r.ringVa        = gWifi.hw.dmaVa + ringOff;
    r.ringIova      = gWifi.hw.dmaIova + ringOff;
    r.hwPtrVa       = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + ptrSlot * 64u);
    r.hwPtrIova     = gWifi.hw.dmaIova + kOffDpPtrShadow + ptrSlot * 64u;
    memset(r.ringVa, 0, nent * esz * 4u);
    wifiCleanInvDcache(r.ringVa, nent * esz * 4u);
    if (isDst) srngProgramDst(r);
    else       srngProgramSrc(r, miscEnableVal);
}

void rxdmaReplenishCookie(uint32_t cookie) {
    if (cookie == 0u || cookie > kDpRxCount) return;
    uint32_t idx = cookie - 1u;
    uint8_t *bufVa = gWifi.hw.dmaVa + kOffDpRxBufs + static_cast<uint64_t>(idx) * kDpBufStride;
    uint64_t bufIova = gWifi.hw.dmaIova + kOffDpRxBufs + static_cast<uint64_t>(idx) * kDpBufStride;
    // Clear first 128B (rx_pkt_tlvs) so stale msdu_done bits can never confuse decodeRxPktTlvs
    memset(bufVa, 0, 128u);
    wifiCleanInvDcache(bufVa, kDpBufStride);

    uint32_t *desc = reinterpret_cast<uint32_t *>(gWifi.rxdmaRingVa) + gWifi.rxdmaHp;
    encodeRxdmaBufDesc(desc, bufIova, cookie);
    wifiCleanInvDcache(desc, 8u);

    gWifi.rxdmaHp = (gWifi.rxdmaHp + 2u) % (kDpRxCount * 2u);
    gWifi.rxdmaReplenished++;
}

void rxdmaFlushHp() {
    if (!gWifi.rxdmaHpVa) return;
    *gWifi.rxdmaHpVa = gWifi.rxdmaHp;
    wifiCleanInvDcache(gWifi.rxdmaHpVa, 64u);
}

void dpProgramReoAndTclRegs() {
    // Configure TCL Bank 0 (STA ETHERNET = 0x00000c04) and Bank 1 (AWDL RAW = 0x00000c00)
    barWr32(gWifi.barVa, kBarTclBank0, kTclBank0StaEthVal);
    barWr32(gWifi.barVa, kBarTclBank1, kTclBank1AwdlRawVal);

    // Configure REO routing -> IX2/IX3 to REO2SW1 (0x11111111), errors & frags to REO_EXCEPTION (0);
    // NEVER overwrite IX0/IX1 (hal_reo_setup_generic_be @ 0x420b44, hal_reo_config_7750 @ 0x4334e8).
    uint32_t reoGen = barRd32(gWifi.barVa, kBarReoGeneralEnable);
    barWr32(gWifi.barVa, kBarReoGeneralEnable, reoGen | 0x0cu);
    uint32_t reoMisc = barRd32(gWifi.barVa, kBarReoMiscCtl);
    barWr32(gWifi.barVa, kBarReoMiscCtl, reoMisc & 0xfe01ffffu); // frag_dst = 0 (REO_EXCEPTION)
    barWr32(gWifi.barVa, kBarReoDstCtrlIx2, 0x11111111u);
    barWr32(gWifi.barVa, kBarReoDstCtrlIx3, 0x11111111u);
    barWr32(gWifi.barVa, kBarReoErrDstMapIx0, 0x00000000u);
    barWr32(gWifi.barVa, kBarReoErrDstMapIx1, 0x00000000u);
    barWr32(gWifi.barVa, kBarReoAgingThres0, 0x186a0u);
    barWr32(gWifi.barVa, kBarReoAgingThres1, 0x186a0u);
    barWr32(gWifi.barVa, kBarReoAgingThres2, 0x186a0u);
    barWr32(gWifi.barVa, kBarReoAgingThres3, 0x09c40u);
}

// Phase 1 UMAC DP Ring Init (stock cds_open -> dp_soc_init, MUST run BEFORE WMI_INIT_CMDID!):
// Verified from wpss_seg06.elf @ 0xc0138a5c (only 1 caller, inside WMI_INIT_CMDID):
//   FW scans RING_SIZE of SW2WBM(0x0b437c), WBM2SW0(0x0b4e08), WBM2SW3(0x0b4f70) ONCE to latch
//   0x0b4014 bit 3 and 0x0b4030 bits 1 & 4, and immediately starts WBM2RXDMA_LINK refill from WBM_IDLE_LINK.
// Verified from qca_cld3_wcn7750.ko dp_hw_link_desc_ring_alloc @ 0x3da428 + dp_link_desc_ring_replenish @ 0x3ba604:
//   WCN7750 ALWAYS uses Contiguous WBM_IDLE_LINK SRNG (0x0b4d3c / 0x0b70b8, MISC=0x43, bm_id=1), NEVER Scatter List!
__attribute__((noinline))
bool wifiInitUmacDpRings() {
    if (gWifi.umacDpReady) return true;
    if (!wifiEnsureBar()) return false;

    // 1. Setup Contiguous WBM_IDLE_LINK SRNG (ring_id=120/0x78, 2048 entries * 8B = 16 KiB, MISC=0x43)
    //    and replenish 1024 x 128B 128B-aligned link descriptors (< nent-1 so HP never wraps to TP=0).
    dpSetupRing(gWifi.dpWbmIdle,  false, kBarWbmIdleLinkR0, kBarWbmIdleLinkR2, 17u, 120u, 2048u,  2u, kOffRingWbmIdle, 0u, 0x43u);
    memset(gWifi.hw.dmaVa + kOffWbmLinkDescs, 0, kWbmLinkCount * kWbmLinkDescSize);
    wifiCleanInvDcache(gWifi.hw.dmaVa + kOffWbmLinkDescs, kWbmLinkCount * kWbmLinkDescSize);
    for (uint32_t i = 0; i < kWbmLinkCount; ++i) {
        uint64_t ldIova = gWifi.hw.dmaIova + kOffWbmLinkDescs + static_cast<uint64_t>(i) * kWbmLinkDescSize;
        encodeWbmLinkDescEntry(reinterpret_cast<uint32_t *>(gWifi.dpWbmIdle.ringVa) + i * 2u, ldIova, i + 1u);
    }
    wifiCleanInvDcache(gWifi.dpWbmIdle.ringVa, gWifi.dpWbmIdle.ringSizeWords * 4u);
    gWifi.dpWbmIdle.hp = kWbmLinkCount * 2u; // 2048 words (< 4096)
    srngWriteDoorbell(gWifi.dpWbmIdle, gWifi.dpWbmIdle.hp);

    // 2. Program remaining WBM, TCL, and REO UMAC SRNGs (exact offsets from hw_srng_table_7750)
    dpSetupRing(gWifi.dpSw2Wbm,   false, kBarSw2WbmRelR0,   kBarSw2WbmRelR2,   18u, 121u,   64u,  8u, kOffRingSw2Wbm,   1u, 0x42u);
    dpSetupRing(gWifi.dpTcl0,     false, kBarTclData0R0,    kBarTclData0R2,    12u,  24u, 1024u,  8u, kOffRingTcl0,     2u, 0x42u);
    dpSetupRing(gWifi.dpWbm2Sw0,  true,  kBarWbm2Sw0R0,     kBarWbm2Sw0R2,     19u, 128u, 1024u,  8u, kOffRingWbm2Sw0,  3u);
    dpSetupRing(gWifi.dpReo2Sw1,  true,  kBarReo2Sw1R0,     kBarReo2Sw1R2,      0u,   1u, 512u,  8u, kOffRingReo2Sw1,  4u);
    dpSetupRing(gWifi.dpReoExc,   true,  kBarReoExcR0,      kBarReoExcR2,       8u,   0u, 512u,  8u, kOffRingReoExc,   5u);
    dpSetupRing(gWifi.dpWbm2Sw3,  true,  kBarWbm2Sw3R0,     kBarWbm2Sw3R2,     22u, 131u, 256u,  8u, kOffRingWbm2Sw3,  6u);
    dpSetupRing(gWifi.dpReoReinj, false, kBarReoReinjectR0, kBarReoReinjectR2,  9u,  16u,  64u,  8u, kOffRingReoReinj, 7u, 0x42u);
    dpSetupRing(gWifi.dpReoCmd,   false, kBarReoCmdR0,      kBarReoCmdR2,      10u,  20u,  64u, 10u, kOffRingReoCmd,   8u, 0x42u);
    dpSetupRing(gWifi.dpReoSt,    true,  kBarReoStatusR0,   kBarReoStatusR2,   11u,  21u,  64u, 28u, kOffRingReoSt,    9u);

    // 3. Program TCL Bank 0 + REO routing/aging
    dpProgramReoAndTclRegs();

    gWifi.umacDpReady = true;
    sm8845_usbcon_printf("[wifi] UMAC DP pre-WMI_INIT UP: WBM_IDLE(misc=0x%x hp=%u tp=%u) + 9 SRNGs + TCL/REO\r\n",
                         barRd32(gWifi.barVa, kBarWbmIdleLinkR0 + 0x10u),
                         barRd32(gWifi.barVa, kBarWbmIdleLinkR2 + 0x00u),
                         barRd32(gWifi.barVa, kBarWbmIdleLinkR2 + 0x04u));
    return true;
}

bool wifiInitDp() {
    if (gWifi.dpReady) return true;
    if (!gWifi.wmiReady || !gWifi.httEp || !wifiEnsureBar()) return false;
    if (!gWifi.umacDpReady && !wifiInitUmacDpRings()) return false;

    // Post-WMI_READY REO/TCL verify + PN-in-dest enable (hal_reo_enable_pn_in_dest_7750 @ 0x42ff3c)
    dpProgramReoAndTclRegs();
    barWr32(gWifi.barVa, kBarReoEnablePnInDest, 1u);

    // 5. Setup LMAC RXDMA_BUF ring pointers in CB78 DMA pool
    gWifi.rxdmaRingVa   = gWifi.hw.dmaVa + kOffRingRxdmaBuf;
    gWifi.rxdmaRingIova = gWifi.hw.dmaIova + kOffRingRxdmaBuf;
    gWifi.rxdmaHpVa     = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + 10u * 64u);
    gWifi.rxdmaHpIova   = gWifi.hw.dmaIova + kOffDpPtrShadow + 10u * 64u;
    gWifi.rxdmaTpVa     = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + 11u * 64u);
    gWifi.rxdmaTpIova   = gWifi.hw.dmaIova + kOffDpPtrShadow + 11u * 64u;
    memset(gWifi.rxdmaRingVa, 0, kDpRxCount * 8u);
    wifiCleanInvDcache(gWifi.rxdmaRingVa, kDpRxCount * 8u);
    *gWifi.rxdmaHpVa = 0u;
    *gWifi.rxdmaTpVa = 0u;
    wifiCleanInvDcache(gWifi.rxdmaHpVa, 128u);
    gWifi.rxdmaHp = 0u;
    gWifi.rxdmaReplenished = 0u;
    wifiResetTxSlots();

    // 5b. Setup LMAC RXDMA_MAC_BUF ring (ring_id=0xb9 -> htt_ring_id=0, SW_TO_HW, pdev_id=1)
    gWifi.rxdmaMacRingVa   = gWifi.hw.dmaVa + kOffRingRxdmaMacBuf;
    gWifi.rxdmaMacRingIova = gWifi.hw.dmaIova + kOffRingRxdmaMacBuf;
    gWifi.rxdmaMacHpVa     = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + 14u * 64u);
    gWifi.rxdmaMacHpIova   = gWifi.hw.dmaIova + kOffDpPtrShadow + 14u * 64u;
    gWifi.rxdmaMacTpVa     = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + 15u * 64u);
    gWifi.rxdmaMacTpIova   = gWifi.hw.dmaIova + kOffDpPtrShadow + 15u * 64u;
    memset(gWifi.rxdmaMacRingVa, 0, kDpRxCount * 8u);
    wifiCleanInvDcache(gWifi.rxdmaMacRingVa, kDpRxCount * 8u);
    *gWifi.rxdmaMacHpVa = 0u;
    *gWifi.rxdmaMacTpVa = 0u;
    wifiCleanInvDcache(gWifi.rxdmaMacHpVa, 128u);

    // 5c. Replenish 511 RX buffers into RXDMA_BUF BEFORE HTT_SRING_SETUP(5) & HTT_SRING_SETUP(0/mac0)!
    //     Verified from stock dp_pdev_init_wifi3 (dp_rx_pdev_buffers_alloc) -> dp_soc_attach_target_wifi3
    //     and WPSS FW wpss_seg06.elf (0xc027a4cc -> 0xc027a394 synchronous HP DMA read + 0xc0236324/0xc027aad4
    //     barrier wait requiring RXDMA_MAC0 hw_hp != 0 after copying from RXDMA_BUF):
    //     If *rxdmaHpVa is 0 when HTT_SRING_SETUP(5) runs, FW's synchronous HP read caches 0 and
    //     HTT_SRING_SETUP(0/mac0) deadlocks WLAN RT0 on qurt_barrier_wait(&rx_ctxt->barrier).
    for (uint32_t c = 1u; c < kDpRxCount; ++c) rxdmaReplenishCookie(c);
    wifiCleanInvDcache(gWifi.rxdmaRingVa, kDpRxCount * 8u);
    rxdmaFlushHp();

    // 6. HTT handshake on httEp (CE4 TX / CE1 RX): VERSION_REQ -> SRING_SETUP(5, 0) -> RX_RING_CFG
    uint32_t verReq[1];
    buildHttVersionReq(verReq);
    gWifi.httVerOk = false;
    (void)htcSend(gWifi.httEp, reinterpret_cast<const uint8_t *>(verReq), 4u);
    for (uint32_t ms = 0; ms < 1000u && !gWifi.httVerOk; ms += 5u) {
        httPollEvents(true);
        IOSleep(5);
    }

    uint32_t sringMsg[14];
    uint32_t sringLen = buildHttSringSetupRxdmaBuf(
        sringMsg, gWifi.rxdmaRingIova, kDpRxCount, gWifi.rxdmaHpIova, gWifi.rxdmaTpIova, kDpBufStride);
    if (!htcSend(gWifi.httEp, reinterpret_cast<const uint8_t *>(sringMsg), static_cast<uint16_t>(sringLen))) {
        sm8845_usbcon_printf("[wifi] DP: HTT SRING_SETUP(5) send failed\r\n");
        return false;
    }

    uint32_t macSringMsg[14];
    uint32_t macSringLen = buildHttSringSetupRxdmaMacBuf(
        macSringMsg, gWifi.rxdmaMacRingIova, kDpRxCount, gWifi.rxdmaMacHpIova, gWifi.rxdmaMacTpIova, 1u);
    if (!htcSend(gWifi.httEp, reinterpret_cast<const uint8_t *>(macSringMsg), static_cast<uint16_t>(macSringLen))) {
        sm8845_usbcon_printf("[wifi] DP: HTT SRING_SETUP(0/mac0) send failed\r\n");
        return false;
    }

    uint32_t rxCfgMsg[29];
    uint32_t rxCfgLen = buildHttRxRingSelectionCfg(rxCfgMsg, kDpBufStride, 1u);
    if (!htcSend(gWifi.httEp, reinterpret_cast<const uint8_t *>(rxCfgMsg), static_cast<uint16_t>(rxCfgLen))) {
        sm8845_usbcon_printf("[wifi] DP: HTT RX_RING_CFG(mac0) send failed\r\n");
        return false;
    }
    // Also configure mac1 (pdev_id=2) matching dp_rxdma_ring_sel_cfg_be @ 0x3a7170
    uint32_t rxCfgLen2 = buildHttRxRingSelectionCfg(rxCfgMsg, kDpBufStride, 2u);
    (void)htcSend(gWifi.httEp, reinterpret_cast<const uint8_t *>(rxCfgMsg), static_cast<uint16_t>(rxCfgLen2));

    // 7. Setup stock WCN7750 MGMT_RX_SRNG (WCNSS_qcom_cfg.ini:38 mgmt_rx_srng_enable=1, FW bit420=1)
    //    Verified from wlan_mgmt_rx_srng_pdev_create_notification @ 0x5f87d8 + dp_send_htt_mgmt_rx_buf_refil_srng_setup:
    //      128-entry SW2HW LMAC ring (htt_ring_id=0x0f), 127 x 3520B bufs, hp=254, WMI_PDEV_PARAM 0xf6 = 1.
    gWifi.mgmtRxRingVa   = gWifi.hw.dmaVa + kOffRingMgmtRx;
    gWifi.mgmtRxRingIova = gWifi.hw.dmaIova + kOffRingMgmtRx;
    gWifi.mgmtRxHpVa     = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + 12u * 64u);
    gWifi.mgmtRxHpIova   = gWifi.hw.dmaIova + kOffDpPtrShadow + 12u * 64u;
    gWifi.mgmtRxTpVa     = reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + kOffDpPtrShadow + 13u * 64u);
    gWifi.mgmtRxTpIova   = gWifi.hw.dmaIova + kOffDpPtrShadow + 13u * 64u;
    memset(gWifi.mgmtRxRingVa, 0, kMgmtRxSrngEntries * 8u);
    for (uint32_t i = 0; i < kMgmtRxSrngEntries - 1u; ++i) {
        uint8_t *bVa = gWifi.hw.dmaVa + kOffMgmtRxBufs + static_cast<uint64_t>(i) * kMgmtRxBufStride;
        uint64_t bIova = gWifi.hw.dmaIova + kOffMgmtRxBufs + static_cast<uint64_t>(i) * kMgmtRxBufStride;
        memset(bVa, 0, 16u);
        wifiCleanInvDcache(bVa, kMgmtRxSrngBufSize);
        encodeMgmtRxBufDesc(reinterpret_cast<uint32_t *>(gWifi.mgmtRxRingVa) + i * 2u, bIova, i);
    }
    wifiCleanInvDcache(gWifi.mgmtRxRingVa, kMgmtRxSrngEntries * 8u);
    gWifi.mgmtRxHp = (kMgmtRxSrngEntries - 1u) * 2u; // 254 dwords
    gWifi.mgmtRxReapIdx = 0u;
    gWifi.mgmtRxAllocIdx = kMgmtRxSrngEntries - 1u;  // 127 (free slot)
    gWifi.mgmtRxSrngReapCount = 0u;
    gWifi.mgmtRxSrngReapEvts = 0u;
    gWifi.mgmtRxSrngOtherLogged = 0u;
    *gWifi.mgmtRxHpVa = gWifi.mgmtRxHp;
    *gWifi.mgmtRxTpVa = 0u;
    wifiCleanInvDcache(gWifi.mgmtRxHpVa, 128u);

    uint32_t mgmtSringMsg[14];
    uint32_t mgmtSringLen = buildHttSringSetupMgmtRxBuf(
        mgmtSringMsg, gWifi.mgmtRxRingIova, kMgmtRxSrngEntries, gWifi.mgmtRxHpIova, gWifi.mgmtRxTpIova);
    bool mgmtHttOk = htcSend(gWifi.httEp, reinterpret_cast<const uint8_t *>(mgmtSringMsg),
                             static_cast<uint16_t>(mgmtSringLen));
    uint8_t reapThrBuf[16];
    uint32_t reapThrLen = buildWmiPdevSetParamCmd(reapThrBuf, gWifi.vdevPdevId, kWmiPdevParamMgmtRxReapThr, 1u);
    bool mgmtThrOk = wmiSendCmd(kWmiCmdPdevSetParam, reapThrBuf, reapThrLen);
    gWifi.mgmtRxSrngReady = mgmtHttOk && mgmtThrOk;

    gWifi.dpReady = true;
    opd_wifi_fault_note(WF_DP_READY);
    sm8845_usbcon_printf("[wifi] DP UP: WBM_IDLE(hp=%u tp=%u en=0x%x/0x%x/0x%x)+TCL(Bank0=0x%x)+REO(IX2=0x%x)+HTT(ver=%u, %u RX bufs, MGMT_SRNG=%u)\r\n",
                         barRd32(gWifi.barVa, kBarWbmIdleLinkR2 + 0x00u),
                         barRd32(gWifi.barVa, kBarWbmIdleLinkR2 + 0x04u),
                         barRd32(gWifi.barVa, kBarWbmInRelEn),
                         barRd32(gWifi.barVa, kBarWbmLinkEn),
                         barRd32(gWifi.barVa, kBarWbmOutRelEn),
                         barRd32(gWifi.barVa, kBarTclBank0),
                         barRd32(gWifi.barVa, kBarReoDstCtrlIx2),
                         gWifi.httVerOk ? 1u : 0u, gWifi.rxdmaReplenished,
                         gWifi.mgmtRxSrngReady ? 1u : 0u);
    return true;
}

void dpReapTxCompLocked() {
    SrngRing &r = gWifi.dpWbm2Sw0;
    const uint32_t hwHp = destinationHead(r);
    uint32_t reaped = 0u;
    while (r.tp != hwHp && reaped < 256u) {
        uint32_t *desc = reinterpret_cast<uint32_t *>(r.ringVa) + r.tp;
        wifiCleanInvDcache(desc, 32u);
        TxCompInfo ci = decodeWbmTxComp(desc);
        if (ci.swCookie >= 1u && ci.swCookie <= kDpTxCount) {
            uint32_t idx = ci.swCookie - 1u;
            if (ci.releaseReason == 0) __atomic_store_n(&gLastTxMs, wifiNowMs(), __ATOMIC_RELAXED);
            const auto done = gWifi.txSlots.release(idx);
            if (done.awdl) {
                // The buffer keeps the frame until the slot is taken again, which needs txLock. Address 1 is the device.
                const uint8_t *dst = gWifi.hw.dmaVa + kOffDpTxBufs + static_cast<uint64_t>(idx) * kDpBufStride + 4u;
                if (done.reportId == 0u && (dst[0] & 1u) == 0u && ci.releaseReason == 0u) {
                    __atomic_store_n(&gWifi.awdlTclArrivedMs, wifiNowMs(), __ATOMIC_RELAXED);
                }
                if (ci.releaseReason == 0u) gWifi.awdlTclCompOk++;
                else gWifi.awdlTclCompErr++;
                gWifi.awdlTxFormat.note(ci);
                gWifi.awdlPaths.done(dst, ci.releaseReason);
                if (gWifi.awdlDataTxMode == kAwdlTxModeDirect && ci.bufSource == kTxReleaseTqm &&
                    (ci.releaseReason == 0u || ci.releaseReason == opd2515_awdl::kAwdlTxNotAcked)) {
                    gWifi.awdlPeerFail.recordResult(dst, ci.releaseReason == 0u, wifiNowMs());
                }
            }
            if (done.reportId != 0u) {
                gWifi.awdlRingRep.push({ done.reportId, ci.bufSource, ci.releaseReason, wifiNowUs() });
            }
            gWifi.txRelHist[ci.releaseReason & 0xfu]++;
        }
        r.tp = (r.tp + r.esz) % r.ringSizeWords;
        gWifi.dpTxComp++;
        reaped++;
    }
    if (reaped > 0u) srngWriteDoorbell(r, r.tp);
}

int wifiTxEthFrame(const uint8_t *frame, uint32_t len, bool forceEapol, uint32_t *outSlot = nullptr) {
    if (!OpdWifiRecovery::dataReady(recovering(), gWifi.dpReady, ringFaulted())) return ENETDOWN;
    if (!frame || len < 14u || len > kDpBufStride) return EINVAL;
    const bool eapolFrame = opd2515_wpa2::isEapolFrame(frame, len);
    // Userspace (eapolclient) may only inject the supplicant EAP exchange
    // (EAP-Packet/Start/Logoff) during an enterprise 802.1X KEYS window, before
    // link UP. EAPOL-Key frames are owned by this driver's software RSN engine
    // and are sent with forceEapol=true. Reject every other pre-UP injection,
    // including EAPOL-Key and EAPOL from a personal/disconnected session.
    if (!forceEapol) {
        if (eapolFrame) {
            const bool supplicantEap = opd2515_wpa2::isEapSupplicantFrame(frame, len);
            const bool allowed = opd2515_wpa2::enterpriseUserspaceEapolTxAllowed(
                gWifi.connEnterprise, gWifi.staState == OPD_STA_KEYS, supplicantEap);
            if (!allowed) {
                const uint32_t rejectCount = ++gWifi.enterpriseEapolTxReject;
                // Rate-limit the serial line: first 16 rejections, then one
                // every 64, so a misbehaving process cannot flood the console.
                // The exact counter above is still incremented for every drop.
                const bool logThis = rejectCount <= 16u || (rejectCount % 64u) == 0u;
                if (logThis) {
                    sm8845_usbcon_printf("[wifi] reject userspace EAPOL TX type=%u ent=%u state=%u (reject=%u)\r\n",
                                         opd2515_wpa2::eapolType(frame, len),
                                         gWifi.connEnterprise ? 1u : 0u,
                                         static_cast<uint32_t>(gWifi.staState),
                                         rejectCount);
                }
                return EACCES;
            }
        } else if (gWifi.staState != OPD_STA_UP) {
            return ENOBUFS;
        }
    }
    if ((gWifiWowCfg & kWowBlockTx) && __atomic_load_n(&gWifiPark, __ATOMIC_ACQUIRE) != kWifiRun) return ENOBUFS;

    wifiEnsureLocks();
    IOLockLock(gWifi.txLock);
    if (recovering() || !gWifi.dpReady || ringFaulted()) {
        IOLockUnlock(gWifi.txLock);
        return ENETDOWN;
    }
    dpReapTxCompLocked();

    const uint32_t slot = gWifi.txSlots.find();
    if (slot >= kDpTxCount) {
        gWifi.dpTxDrop++;
        IOLockUnlock(gWifi.txLock);
        return ENOBUFS;
    }

    uint32_t nextHp = (gWifi.dpTcl0.hp + gWifi.dpTcl0.esz) % gWifi.dpTcl0.ringSizeWords;
    wifiCleanInvDcache(gWifi.dpTcl0.hwPtrVa, 64u);
    const uint32_t dmaTp = *gWifi.dpTcl0.hwPtrVa;
    uint32_t tclTp = dmaTp;
    if (nextHp == tclTp) {
        tclTp = barRd32(gWifi.barVa, gWifi.dpTcl0.r2 + 4u);
    }
    if (!validTxTail(gWifi.dpTcl0, dmaTp, nextHp == dmaTp, tclTp) || nextHp == tclTp) {
        gWifi.dpTxDrop++;
        IOLockUnlock(gWifi.txLock);
        return ENOBUFS;
    }

    gWifi.txSlots.take(slot, false);
    if (outSlot) *outSlot = slot;
    uint8_t *bufVa   = gWifi.hw.dmaVa + kOffDpTxBufs + static_cast<uint64_t>(slot) * kDpBufStride;
    uint64_t bufIova = gWifi.hw.dmaIova + kOffDpTxBufs + static_cast<uint64_t>(slot) * kDpBufStride;
    memcpy(bufVa, frame, len);
    wifiCleanInvDcache(bufVa, len);

    bool isEapol = forceEapol || (frame[12] == 0x88u && frame[13] == 0x8eu);
    uint32_t *desc = reinterpret_cast<uint32_t *>(gWifi.dpTcl0.ringVa) + gWifi.dpTcl0.hp;
    encodeTclDataCmd(desc, bufIova, slot + 1u, static_cast<uint16_t>(len), 0u, 0u, isEapol);
    wifiCleanInvDcache(desc, 32u);

    gWifi.dpTcl0.hp = nextHp;
    srngWriteDoorbell(gWifi.dpTcl0, gWifi.dpTcl0.hp);
    gWifi.dpTxOk++;
    if (!isEapol) {
        gWifi.en0LastDataMs = wifiNowMs();
        gWifi.staTraffic.noteTx(frame);
    }
    if (isEapol) gWifi.eapolTxCount++;
    IOLockUnlock(gWifi.txLock);
    return 0;
}

void wifiApplyPostConnectParams();

bool wifiInstallWpa2Key(uint32_t keyIdx, uint32_t keyFlags, uint32_t cipher,
                        const uint8_t *key, uint32_t keyLen, const uint8_t *rsc) {
    gWifi.groupKeys.waiting = false;
    gWifi.gotInstallKeyComp = false;
    gWifi.installKeyStatus = 0xffu;
    uint8_t tkipSwapped[32];
    const uint8_t *keyPtr = key;
    if (cipher == kWmiCipherTkip && keyFlags == kWmiKeyGroup && key && keyLen == 32u) {
        opd2515_wpa2::swapTkipMicForSta(tkipSwapped, key);
        keyPtr = tkipSwapped;
    }
    uint32_t len = buildWmiVdevInstallKeyCmd(
        gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 0u, gWifi.connBssid,
        keyIdx, keyFlags, cipher, keyPtr, keyLen, rsc);
    if (len && wmiSendCmd(kWmiCmdVdevInstallKey, gWifi.wmiTlvBuf, len)) {
        for (uint32_t ms = 0; ms < 500u && !gWifi.gotInstallKeyComp; ms += 2u) {
            wmiDrainEvents(8u, false);
            IOSleep(2);
        }
    }
    bool ok = gWifi.gotInstallKeyComp && gWifi.installKeyStatus == 0u;
    if (!ok) {
        sm8845_usbcon_printf("[wifi] ERROR: INSTALL_KEY idx=%u flags=0x%x failed (got=%u st=%u)\r\n",
                             keyIdx, keyFlags, gWifi.gotInstallKeyComp ? 1u : 0u, gWifi.installKeyStatus);
    }
    return ok;
}

// Installs those of the session's group keys that `want` names. Returns the ones that are not installed.
__attribute__((noinline))
uint8_t wifiInstallGroupKeys(uint8_t want, uint16_t *failSt) {
    if (want & kGroupKeyGtk) {
        const uint32_t gtkLen = gWifi.wpa2.gtkLen ? gWifi.wpa2.gtkLen : 16u;
        const uint32_t gtkCipher = (gtkLen >= 32u) ? kWmiCipherTkip : kWmiCipherAesCcm;
        if (!wifiInstallWpa2Key(gWifi.wpa2.gtkKeyIdx, kWmiKeyGroup, gtkCipher, gWifi.wpa2.gtk, gtkLen, gWifi.wpa2.gtkRsc)) {
            *failSt = static_cast<uint16_t>(gWifi.gotInstallKeyComp ? gWifi.installKeyStatus : 0xfdu);
            return want;
        }
        gWifi.groupWatch.keyInstalled(gWifi.grpRead, gWifi.grpMissed);
        want &= static_cast<uint8_t>(~kGroupKeyGtk);
    }
    if (want & kGroupKeyIgtk) {
        if (!wifiInstallWpa2Key(gWifi.wpa2.igtkKeyIdx, kWmiKeyGroup, kWmiCipherAesCmac,
                                gWifi.wpa2.igtk, 16u, gWifi.wpa2.igtkIpn)) {
            *failSt = static_cast<uint16_t>(gWifi.gotInstallKeyComp ? gWifi.installKeyStatus : 0xfcu);
            return want;
        }
        want &= static_cast<uint8_t>(~kGroupKeyIgtk);
    }
    return want;
}

// Worker thread: tries again with the group keys that the firmware did not take, then ends the connection.
__attribute__((noinline))
void wifiGroupKeyTick(uint64_t nowMs) {
    GroupKeyRetry &g = gWifi.groupKeys;
    if (g.missing == 0u || __atomic_load_n(&gWifi.pendDisconnect, __ATOMIC_ACQUIRE)) return;
    if (gWifi.staState != OPD_STA_UP) return g.stop();
    if (gWifi.gotInstallKeyComp && gWifi.installKeyStatus == 0u) g.lateSuccess();
    const uint32_t status = gWifi.installKeyStatus;
    const KeyStep step = g.step(nowMs);
    if (step == KeyStep::Retry) {
        const uint8_t want = g.missing;
        uint16_t st = 0u;
        const uint8_t left = wifiInstallGroupKeys(want, &st);
        sm8845_usbcon_printf("[wifi] group key install, retry %u/%u: wanted=%u missing=%u status=%u\r\n", g.tries, kGroupKeyRetries, want, left, st);
        g.tried(want, left, !gWifi.gotInstallKeyComp, wifiNowMs());
    } else if (step == KeyStep::Lost) {
        sm8845_usbcon_printf("[wifi] the firmware does not take the new group key (status=%u): disconnecting\r\n", status);
        opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_KEY_INSTALL, static_cast<uint16_t>(status),
                           gWifi.connFreqMhz, gWifi.connAkm,
                           static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                           gWifi.connSsid, gWifi.connSsidLen);
        __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
        if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(16); // 802.11 reason: group key handshake timeout
    }
}

// Worker thread, after wifiPollDp(): ends a connection on which none of the AP's group frames decrypts any more, see
// GroupFrameWatch. The way out is the one of wifiGroupKeyTick().
__attribute__((noinline))
void wifiGroupFrameTick(uint64_t nowMs) {
    GroupFrameWatch &w = gWifi.groupWatch;
    const bool up = gWifi.staState == OPD_STA_UP && !__atomic_load_n(&gWifi.pendDisconnect, __ATOMIC_ACQUIRE);
    const GroupStep step = w.look(gWifi.grpRead, gWifi.grpMissed, up, nowMs);
    if (step == GroupStep::FirstMiss) {
        sm8845_usbcon_printf("[wifi] a group frame of the AP does not decrypt (key index %u; under this key one did: %u, armed: %u)\r\n",
                             gWifi.grpMissedKey, w.read ? 1u : 0u, w.armed ? 1u : 0u);
    } else if (step == GroupStep::Lost) {
        const bool rejoin = __atomic_load_n(&gWifi.saQueryOn, __ATOMIC_ACQUIRE);
        sm8845_usbcon_printf("[wifi] group key lost: %u group frames of the AP in %llu ms and none decrypts (key index %u): %s\r\n",
                             w.missed, static_cast<unsigned long long>(nowMs - w.since), gWifi.grpMissedKey,
                             rejoin ? "disconnecting to join again" : "wifi_auto_rejoin is off, staying");
        if (!rejoin) return;
        __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
        if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(16); // 802.11 reason: group key handshake timeout
    }
}

void wifiApplyEnterpriseMskIfPending() {
    if (!gWifi.lock) return;
    IOLockLock(gWifi.lock);
    if (!gWifi.enterpriseMskPending) {
        IOLockUnlock(gWifi.lock);
        return;
    }

    uint8_t pmk[32] = {};
    uint8_t snonce[32] = {};
    memcpy(pmk, gWifi.enterprisePmk, sizeof(pmk));
    const uint8_t groupCipher = gWifi.connGroupCipher;
    const uint8_t akm = gWifi.connAkm;
    const bool pmf = gWifi.connPmf;
    const bool h2e = gWifi.connH2e;
    const uint16_t rsnCap = gWifi.connRsnCap;
    uint64_t seed[3] = { mach_absolute_time(), wifiNowMs(),
                          static_cast<uint64_t>(gWifi.mgmtDescSeq) ^ 0x454150u };
    opd2515_sae::hmacSha256(gWifi.macAddr, 6u, reinterpret_cast<const uint8_t *>(seed), sizeof(seed),
                            gWifi.connBssid, 6u, snonce);
    wpa2InitSession(&gWifi.wpa2, gWifi.macAddr, gWifi.connBssid, pmk, snonce,
                    groupCipher, akm, pmf, h2e);
    gWifi.wpa2.rsnCapOverride = rsnCap;
    gWifi.enterpriseMskPending = false;
    gWifi.enterpriseMskReady = true;
    gWifi.stateDeadlineMs = wifiNowMs() + 30000u;
    IOLockUnlock(gWifi.lock);

    memset(pmk, 0, sizeof(pmk));
    memset(snonce, 0, sizeof(snonce));
    sm8845_usbcon_printf("[wifi] ENTERPRISE MSK applied by worker akm=%u rsnCap=0x%04x\r\n", akm, rsnCap);
}

void wifiHandleEapolRx(const uint8_t *eth, uint32_t ethLen) {
    gWifi.eapolRxCount++;
    wifiApplyEnterpriseMskIfPending();
    uint16_t keyInfo = (ethLen >= 21u) ? static_cast<uint16_t>((eth[19] << 8) | eth[20]) : 0u;
    uint8_t  eVer    = (ethLen >= 15u) ? eth[14] : 0u;
    uint8_t  eDesc   = (ethLen >= 19u) ? eth[18] : 0u;
    uint16_t eKdLen  = (ethLen >= 113u) ? static_cast<uint16_t>((eth[111] << 8) | eth[112]) : 0u;
    sm8845_usbcon_printf("[wifi] WPA2 EAPOL RX #%u len=%u keyInfo=0x%04x ver=%u desc=%u kd=%u state=%u t=%llu\r\n",
                         gWifi.eapolRxCount, ethLen, keyInfo, eVer, eDesc, eKdLen,
                         static_cast<uint32_t>(gWifi.staState),
                         static_cast<unsigned long long>(wifiNowMs()));
    if (!gWifi.connWpa2) {
        sm8845_usbcon_printf("[wifi] EAPOL RX ignored (connWpa2=0 len=%u)\r\n", ethLen);
        return;
    }
    if (gWifi.connEnterprise) {
        bool mskReady = false;
        if (gWifi.lock) IOLockLock(gWifi.lock);
        mskReady = gWifi.enterpriseMskReady;
        if (gWifi.lock) IOLockUnlock(gWifi.lock);
        if (!mskReady) {
            // AP can send M1 before eapolclient delivers MSK. Do not run the
            // zero-PMK engine; the AP retransmits M1 after MSK is armed.
            gWifi.enterpriseEarlyKeyDrops++;
            sm8845_usbcon_printf("[wifi] ENTERPRISE EAPOL-Key before MSK; drop early key #%u (drops=%u)\r\n",
                                 gWifi.eapolRxCount, gWifi.enterpriseEarlyKeyDrops);
            return;
        }
    }

    EapolAction act = wpa2ProcessEapol(
        &gWifi.wpa2, eth, ethLen,
        gWifi.eapolReplyBuf, sizeof(gWifi.eapolReplyBuf), gWifi.eapolScratch);

    if (act.micFailed) {
        sm8845_usbcon_printf("[wifi] WPA2 EAPOL MIC verification FAILED (len=%u keyInfo=0x%04x, wrong passphrase?)\r\n",
                             ethLen, keyInfo);
        if (gWifi.staState == OPD_STA_KEYS) {
            opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_MIC_FAIL, keyInfo,
                               gWifi.connFreqMhz, gWifi.connAkm,
                               static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                               gWifi.connSsid, gWifi.connSsidLen);
            gWifi.lastConnResult = OPD_WIFI_RES_BAD_KEY;
            gWifi.staState = OPD_STA_IDLE;
            __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
            if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_BAD_KEY);
        }
        return;
    }

    if (!act.sendReply) {
        sm8845_usbcon_printf("[wifi] WPA2 EAPOL RX no-action (len=%u keyInfo=0x%04x hasPtk=%u)\r\n",
                             ethLen, keyInfo, gWifi.wpa2.hasPtk ? 1u : 0u);
    }

    if (act.sendReply && act.replyLen >= 113u) {
        uint32_t m4Slot = kDpTxCount;
        int txRc = wifiTxEthFrame(gWifi.eapolReplyBuf, act.replyLen, true, &m4Slot);
        sm8845_usbcon_printf("[wifi] WPA2 EAPOL TX reply (%u B, keyInfo=0x%04x, ptk=%u gtk=%u done=%u) -> %d\r\n",
                             act.replyLen, keyInfo, act.installPtk ? 1u : 0u, act.installGtk ? 1u : 0u,
                             act.completed ? 1u : 0u, txRc);
        if (act.installPtk && txRc == 0 && m4Slot < kDpTxCount) {
            // Wait up to 80ms for THIS exact cleartext M4 slot to finish OTA TX before installing PTK.
            // Checking the slot avoids being fooled by stale M2/AWDL completions reaped inside wifiTxEthFrame().
            bool m4Done = false;
            for (uint32_t ms = 0; ms < 80u; ms += 2u) {
                IOSleep(2);
                wifiEnsureLocks();
                IOLockLock(gWifi.txLock);
                dpReapTxCompLocked();
                m4Done = !gWifi.txSlots.busy[m4Slot];
                IOLockUnlock(gWifi.txLock);
                if (m4Done) break;
            }
            if (!m4Done) {
                sm8845_usbcon_printf("[wifi] WARN: EAPOL M4 slot=%u not reaped after 80ms\r\n", m4Slot);
            }
        }
    }

    bool keysOk = true;
    uint16_t keyFailSt = 0u;
    if (act.installPtk) {
        if (!wifiInstallWpa2Key(0u, kWmiKeyPairwise, kWmiCipherAesCcm, gWifi.wpa2.ptk + 32u, 16u, nullptr)) {
            keysOk = false;
            keyFailSt = static_cast<uint16_t>(gWifi.gotInstallKeyComp ? gWifi.installKeyStatus : 0xfeu);
        }
    }
    const uint8_t groupKeys = static_cast<uint8_t>((act.installGtk ? kGroupKeyGtk : 0u) | (act.installIgtk ? kGroupKeyIgtk : 0u));
    if (keysOk && groupKeys != 0u) {
        const uint8_t left = wifiInstallGroupKeys(groupKeys, &keyFailSt);
        keysOk = left == 0u;
        if (gWifi.staState == OPD_STA_UP) gWifi.groupKeys.tried(groupKeys, left, !gWifi.gotInstallKeyComp, wifiNowMs());
    }
    if (!keysOk && gWifi.staState == OPD_STA_KEYS) {
        opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_KEY_INSTALL, keyFailSt,
                           gWifi.connFreqMhz, gWifi.connAkm,
                           static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                           gWifi.connSsid, gWifi.connSsidLen);
        gWifi.lastConnResult = OPD_WIFI_RES_FAIL;
        gWifi.staState = OPD_STA_IDLE;
        __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
        __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
        if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_FAIL);
        return;
    }
    if (act.completed && gWifi.staState == OPD_STA_KEYS) {
        gWifi.only20Unproven = false;
        uint8_t pbuf[0x18u];
        uint32_t plen = buildWmiPeerSetParamCmd(pbuf, 0u, gWifi.connBssid, kPeerParamAuthorize, 1u);
        (void)wmiSendCmd(kWmiCmdPeerSetParam, pbuf, plen);

        gWifi.staState = OPD_STA_UP;
        gWifi.lastConnResult = OPD_WIFI_RES_OK;
        wifiApplyPostConnectParams();
        opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_OK, 0u,
                           gWifi.connFreqMhz, gWifi.connAkm,
                           static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                           gWifi.connSsid, gWifi.connSsidLen);
        __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[wifi] %s 4-WAY COMPLETE! Link UP (%.*s, %u MHz, bw=%u he=%u pmf=%u igtk=%u AID=%u)\r\n",
                             (gWifi.connAkm == opd2515_wpa2::kRsnAkmSae) ? "WPA3-SAE" :
                             ((gWifi.connAkm == opd2515_wpa2::kRsnAkmPskSha256) ? "WPA2-SHA256" : "WPA2-PSK"),
                             gWifi.connSsidLen, reinterpret_cast<const char *>(gWifi.connSsid),
                             gWifi.connFreqMhz, gWifi.connBwMhz, gWifi.connHe ? 1u : 0u,
                             gWifi.connPmf ? 1u : 0u, gWifi.wpa2.hasIgtk ? 1u : 0u, gWifi.connAid);
        if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_OK);
    }
}

// `ri`: the REO descriptor the frame came with, if any.
__attribute__((noinline))
void wifiAwdlNoteRx(const uint8_t *raw, uint32_t len, const ReoDestInfo *ri) {
    if ((raw[0] & 0x0cu) != 0x08u) return;
    uint64_t cntvct = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
    const opd2515_awdl::AwdlRxMeter::Desc d = { ri != nullptr, ri && ri->mpduRetry, ri && ri->ampdu, ri ? ri->tid : uint8_t{0} };
    gWifi.awdlRxMeter.note(raw, len, d, gWifi.awdl.slotOf(raw + 10u, gWifi.awdl.clock.nowTsfUs(cntvct)), wifiNowUs());
}

// A receive buffer the hardware could not decrypt, its cache lines already invalidated: counted for GroupFrameWatch.
void wifiNoteUndecrypted(const uint8_t *buf) {
    uint8_t keyIndex = 0u;
    switch (classifyUndecrypted(buf, kDpBufStride, gWifi.connBssid, keyIndex)) {
    case Undecrypted::ApGroup:
        gWifi.grpMissed++;
        gWifi.grpMissedKey = keyIndex;
        break;
    case Undecrypted::Other: gWifi.grpOther++; break;
    case Undecrypted::NotRaw: gWifi.grpNotRaw++; break;
    }
}

// A buffer that WBM2SW_RELEASE returns with an RXDMA decrypt error, before it goes back to the refill ring.
void wifiNoteUndecryptedCookie(uint32_t cookie) {
    if (cookie == 0u || cookie > kDpRxCount) return;
    uint8_t *buf = gWifi.hw.dmaVa + kOffDpRxBufs + static_cast<uint64_t>(cookie - 1u) * kDpBufStride;
    wifiCleanInvDcache(buf, kDpBufStride);
    wifiNoteUndecrypted(buf);
}

void dpProcessRxCookie(uint32_t cookie, uint32_t &delivered, bool fromExc = false, const ReoDestInfo *ri = nullptr) {
    if (cookie == 0u || cookie > kDpRxCount) return;
    uint32_t idx = cookie - 1u;
    uint8_t *buf = gWifi.hw.dmaVa + kOffDpRxBufs + static_cast<uint64_t>(idx) * kDpBufStride;
    wifiCleanInvDcache(buf, kDpBufStride);

    RxPktTlvInfo tlv = decodeRxPktTlvs(buf);
    if (tlv.msduDone && !tlv.hasErr && tlv.decapFmt == 0u &&
        tlv.msduLen >= opd2515_awdl::kAwdlRawDataHdrLen &&
        (tlv.ethOffset + tlv.msduLen) <= kDpBufStride) {
        // RAW 802.11 QoS-Data / A-MSDU frame from AWDL vdev 1 (RX_DECAP_TYPE = 0)
        const uint8_t *raw = buf + tlv.ethOffset;
        wifiAwdlNoteRx(raw, tlv.msduLen, ri);
        if (ri && (raw[0] & 0x0cu) == 0x08u && (raw[4] & 1u) == 0u) gWifi.awdlRxFormat.note(tlv, *ri);
        uint32_t firstEthLen = 0u;
        uint8_t  firstEt0 = 0u, firstEt1 = 0u;
        uint32_t emitted = opd2515_awdl::decapAwdlRaw80211Multi(
            raw, tlv.msduLen, gWifi.awdlRxEthBuf, sizeof(gWifi.awdlRxEthBuf), &gWifi.awdl.drops,
            [&](const uint8_t *eth, uint32_t ethLen) {
                if (firstEthLen == 0u) {
                    firstEthLen = ethLen;
                    if (ethLen >= 14u) { firstEt0 = eth[12]; firstEt1 = eth[13]; }
                }
                if (ethLen >= 14u && memcmp(eth + 6u, gWifi.awdlMac, 6u) != 0) {
                    gWifi.awdl.rxDataTotal++;
                    if ((eth[0] & 1u) == 0u) {
                        wifiNoteAwdlHwPeer(eth + 6u, 0u, 0u);
                        gWifi.awdl.noteUnicast(eth + 6u, wifiNowMs());
                    }
                    if (gWifi.awdlEvents && gWifi.awdlEvents->on_rx_eth) {
                        gWifi.awdlEvents->on_rx_eth(eth, ethLen);
                        delivered++;
                    }
                }
            });
        if (emitted > 0u) gWifi.awdlLastDataMs = wifiNowMs();
        if (gWifi.awdlRawRxLogged < 8u) {
            gWifi.awdlRawRxLogged++;
            sm8845_usbcon_printf(
                "[awdl] RAW RX #%u rawLen=%u n=%u ethLen=%u fc=%02x%02x qos=%02x%02x pad=%u sa=%02x:%02x:%02x:%02x:%02x:%02x et=%02x%02x\r\n",
                gWifi.awdlRawRxLogged, tlv.msduLen, emitted, firstEthLen, raw[0], raw[1],
                raw[24], raw[25], tlv.l3Pad,
                raw[10], raw[11], raw[12], raw[13], raw[14], raw[15], firstEt0, firstEt1);
        }
        if (emitted == 0u && gWifi.awdlBadLlcLogged < 12u) {
            gWifi.awdlBadLlcLogged++;
            sm8845_usbcon_printf(
                "[awdl] RAW BAD #%u len=%u pad=%u fc=%02x%02x qos=%02x%02x h24..47:",
                gWifi.awdlBadLlcLogged, tlv.msduLen, tlv.l3Pad, raw[0], raw[1], raw[24], raw[25]);
            uint32_t dumpEnd = (tlv.msduLen < 48u) ? tlv.msduLen : 48u;
            for (uint32_t bi = 24u; bi < dumpEnd; ++bi) {
                sm8845_usbcon_printf(" %02x", raw[bi]);
            }
            sm8845_usbcon_printf("\r\n");
        }
        gWifi.dpRxOk++;
        rxdmaReplenishCookie(cookie);
        return;
    }
    if (tlv.msduDone && !tlv.hasErr && tlv.msduLen >= 14u && (tlv.ethOffset + tlv.msduLen) <= kDpBufStride) {
        const uint8_t *eth = buf + tlv.ethOffset;
        uint32_t ethLen = tlv.msduLen;
        // en0 has one peer, the AP. A group destination in an MPDU sent to a group address decrypted under the AP's group key;
        // in one sent to us alone (an A-MSDU subframe, the AP's multicast to unicast) under the pairwise key.
        if (eth[0] & 1u) {
            if (tlv.mcbc) gWifi.grpRead++;
            else          gWifi.grpToUs++;
        }
        if (memcmp(eth + 6u, gWifi.macAddr, 6u) != 0) gWifi.staTraffic.noteRx(eth, wifiNowMs());
        if (ri && (eth[0] & 1u) == 0u) gWifi.en0RxFormat.note(tlv, *ri);
        if (memcmp(eth + 6u, gWifi.macAddr, 6u) == 0) {
            // Drop AP-echoed self-broadcast/multicast frames (standard IEEE 802.11 STA filter)
        } else if (eth[12] == 0x88u && eth[13] == 0x8eu && !gWifi.eapolFrom.takes(eth + 6u, gWifi.connBssid)) {
            // Counted there: not from the access point
        } else if (opd2515_wpa2::isEapSupplicantFrame(eth, ethLen) && gWifi.connEnterprise) {
            // EAP-Packet/Start/Logoff belong to macOS eapolclient over NDRV.
            // EAPOL-Key is handled below by the driver's host-tested RSN engine.
            gWifi.stateDeadlineMs = wifiNowMs() + 180000ULL;
            if (gWifi.cb.onRxEth) {
                gWifi.cb.onRxEth(eth, ethLen);
                delivered++;
            }
        } else if (eth[12] == 0x88u && eth[13] == 0x8eu) {
            wifiHandleEapolRx(eth, ethLen);
        } else if (gWifi.staState == OPD_STA_UP && gWifi.cb.onRxEth) {
            gWifi.en0LastDataMs = wifiNowMs();
            __atomic_store_n(&gLastRxMs, wifiNowMs(), __ATOMIC_RELAXED);
            wifiLinkHeard("data");
            gWifi.cb.onRxEth(eth, ethLen);
            delivered++;
        } else if (gWifi.staState == OPD_STA_KEYS && gWifi.dpRxKeysNonEapolLogged < 4u) {
            gWifi.dpRxKeysNonEapolLogged++;
            sm8845_usbcon_printf("[wifi] DP RX (KEYS non-EAPOL #%u) len=%u et=%02x%02x decap=%u pad=%u h=%02x%02x%02x%02x%02x%02x\r\n",
                                 gWifi.dpRxKeysNonEapolLogged, ethLen, eth[12], eth[13], tlv.decapFmt, tlv.l3Pad,
                                 eth[0], eth[1], eth[2], eth[3], eth[4], eth[5]);
        }
        gWifi.dpRxOk++;
        if (fromExc) {
            gWifi.dpRxExcOk++;
            if (eth[0] == 0xffu && eth[1] == 0xffu && eth[2] == 0xffu && eth[3] == 0xffu && eth[4] == 0xffu && eth[5] == 0xffu)
                gWifi.dpRxExcBcast++;
            else if (eth[0] & 1u)
                gWifi.dpRxExcMcast++;
            else
                gWifi.dpRxExcUcast++;
        } else {
            gWifi.dpRxSw1Ok++;
        }
    } else {
        gWifi.dpRxErr++;
        if (tlv.decryptErr) wifiNoteUndecrypted(buf);
        if (gWifi.dpRxErrLogged < 8u) {
            gWifi.dpRxErrLogged++;
            sm8845_usbcon_printf("[wifi] DP RX err #%u cookie=%u done=%u err=%u len=%u pad=%u decap=%u w28=%08x w38=%08x w3c=%08x\r\n",
                                 gWifi.dpRxErrLogged, cookie, tlv.msduDone ? 1u : 0u, tlv.hasErr ? 1u : 0u,
                                 tlv.msduLen, tlv.l3Pad, tlv.decapFmt,
                                 rdLe32(buf + 0x28u), rdLe32(buf + 0x38u), rdLe32(buf + 0x3cu));
        }
    }
    rxdmaReplenishCookie(cookie);
}

constexpr uint32_t kMaxLinkChain = 16u;

uint32_t dpSw2WbmFreeSlots() {
    SrngRing &r = gWifi.dpSw2Wbm;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    uint32_t hwTp = *r.hwPtrVa;
    if (!validRingOffset(hwTp, r.ringSizeWords, r.esz)) return 0u;
    uint32_t usedWords = (r.hp + r.ringSizeWords - hwTp) % r.ringSizeWords;
    uint32_t usedSlots = usedWords / r.esz;
    return (usedSlots + 1u < r.nent) ? (r.nent - 1u - usedSlots) : 0u;
}

bool dpReturnLinkDesc(uint32_t addrLo, uint32_t addrHiInfo) {
    SrngRing &r = gWifi.dpSw2Wbm;
    uint32_t nextHp = (r.hp + r.esz) % r.ringSizeWords;
    wifiCleanInvDcache(r.hwPtrVa, 64u);
    if (nextHp == *r.hwPtrVa) return false;
    uint32_t *desc = reinterpret_cast<uint32_t *>(r.ringVa) + r.hp;
    // action=0 (HAL_BM_ACTION_PUT_IN_IDLE_LIST) per stock dp_rx_msdus_drop @ 0x3e6a8c & dp_rx_err_process @ 0x3ea61c
    encodeSw2WbmLinkReturn(desc, addrLo, addrHiInfo, 0u);
    wifiCleanInvDcache(desc, 32u);
    r.hp = nextHp;
    srngWriteDoorbell(r, r.hp);
    return true;
}

// Walk a chained WBM MSDU link descriptor list (up to kMaxLinkChain hops), process or
// replenish all MSDU cookies, and return every link descriptor to WBM_IDLE via SW2WBM.
// `undecrypted`: the buffers that are not delivered carry an RXDMA decrypt error, see wifiNoteUndecrypted().
bool dpDrainLinkDescChain(uint32_t firstLo, uint32_t firstHi, uint32_t firstCookie,
                          bool deliver, bool isExc, uint32_t &delivered, const ReoDestInfo *ri = nullptr,
                          bool undecrypted = false) {
    if (dpSw2WbmFreeSlots() < kMaxLinkChain) return false;
    uint32_t curLo = firstLo;
    uint32_t curHi = firstHi;
    uint32_t curCookie = firstCookie;
    for (uint32_t hop = 0u; hop < kMaxLinkChain && curCookie >= 1u && curCookie <= kWbmLinkCount; ++hop) {
        gWifi.dpRxLinkDescs++;
        uint8_t *ld = gWifi.hw.dmaVa + kOffWbmLinkDescs +
                      static_cast<uint64_t>(curCookie - 1u) * kWbmLinkDescSize;
        wifiCleanInvDcache(ld, kWbmLinkDescSize);
        uint32_t nextLo = rdLe32(ld + 0x04u);
        uint32_t nextHi = rdLe32(ld + 0x08u);
        for (uint32_t m = 0u; m < 6u; ++m) {
            uint32_t mLo = rdLe32(ld + 0x20u + m * 16u);
            uint32_t mHi = rdLe32(ld + 0x24u + m * 16u);
            if (mLo == 0u && (mHi & 0xffu) == 0u) break;
            uint32_t c = (mHi >> 12) & 0xfffffu;
            if (c >= 1u && c <= kDpRxCount) {
                if (deliver) {
                    dpProcessRxCookie(c, delivered, isExc, ri);
                } else {
                    if (undecrypted) wifiNoteUndecryptedCookie(c);
                    rxdmaReplenishCookie(c);
                }
            }
        }
        if (!dpReturnLinkDesc(curLo, curHi)) gWifi.dpRxLinkReturnFail++;
        if (nextLo == 0u && (nextHi & 0xffu) == 0u) break;
        curLo = nextLo;
        curHi = nextHi;
        curCookie = (nextHi >> 12) & 0xfffffu;
    }
    return true;
}

void dpPollReoRing(SrngRing &r, bool isExc, uint32_t &delivered) {
    const uint32_t hwHp = destinationHead(r);
    uint32_t count = 0u;
    while (r.tp != hwHp && count < 256u) {
        uint32_t *desc = reinterpret_cast<uint32_t *>(r.ringVa) + r.tp;
        wifiCleanInvDcache(desc, 32u);
        ReoDestInfo ri = decodeReoDestDesc(desc);
        if (ri.isLinkDesc && ri.swCookie >= 1u && ri.swCookie <= kWbmLinkCount &&
            dpSw2WbmFreeSlots() < kMaxLinkChain) {
            break;
        }
        if (isExc) {
            gWifi.dpRxExc++;
            __atomic_fetch_add(&gWifi.reoErrors[ri.reoErrCode], 1u, __ATOMIC_RELAXED);
        }
        // Drop NON_BA_DUPLICATE (3) and BA_DUPLICATE (4) on REO_EXC (ath12k hal_reo_dest_ring_error_code)
        // while STILL replenishing RXDMA buffers & returning link descs (zero leak, zero DUP! packets).
        const bool dropDup = isExc && (ri.reoErrCode == 3u || ri.reoErrCode == 4u);
        if (dropDup) gWifi.dpRxReoDupDrop++;

        if (!ri.isLinkDesc) {
            if (dropDup) rxdmaReplenishCookie(ri.swCookie);
            else         dpProcessRxCookie(ri.swCookie, delivered, isExc, &ri);
        } else if (ri.swCookie >= 1u && ri.swCookie <= kWbmLinkCount) {
            (void)dpDrainLinkDescChain(desc[0], desc[1], ri.swCookie, !dropDup, isExc, delivered, &ri);
        }

        r.tp = (r.tp + r.esz) % r.ringSizeWords;
        count++;
    }
    if (count > 0u) srngWriteDoorbell(r, r.tp);
}

uint32_t wifiPollDp() {
    if (!gWifi.dpReady) return 0u;
    wifiReapMgmtRxSrng();
    uint32_t delivered = 0u;
    uint32_t prevRepl = gWifi.rxdmaReplenished;

    dpPollReoRing(gWifi.dpReo2Sw1, false, delivered);
    dpPollReoRing(gWifi.dpReoExc,  true,  delivered);

    // Reap WBM2SW_RELEASE[3] (RX buffers returned by REO/RXDMA error paths; deliver valid MSDUs like stock dp_rx_wbm_err_process)
    {
        SrngRing &r = gWifi.dpWbm2Sw3;
        const uint32_t hwHp = destinationHead(r);
        uint32_t cnt = 0u;
        while (r.tp != hwHp && cnt < 64u) {
            uint32_t *desc = reinterpret_cast<uint32_t *>(r.ringVa) + r.tp;
            wifiCleanInvDcache(desc, 32u);
            WbmRxErrInfo we = decodeWbmRxErrDesc(desc);
            if (gWifi.dpWbmRelLogged < 8u) {
                gWifi.dpWbmRelLogged++;
                sm8845_usbcon_printf("[wifi] WBM2SW3 #%u cookie=%u src=%u reoErr=%u rxdmaErr=%u link=%u w2=%08x\r\n",
                                     gWifi.dpWbmRelLogged, we.swCookie, we.errSrc, we.reoErrCode,
                                     we.rxdmaErrCode, we.isLinkDesc ? 1u : 0u, desc[2]);
            }
            if (we.isLinkDesc && we.swCookie >= 1u && we.swCookie <= kWbmLinkCount &&
                dpSw2WbmFreeSlots() < kMaxLinkChain) {
                break;
            }
            // release source 1 (RXDMA) with rxdma_error_code 3: a frame the hardware could not decrypt
            const bool undecrypted = we.errSrc == 1u && we.rxdmaErrCode == kRxdmaErrDecrypt;
            if (!we.isLinkDesc && we.swCookie >= 1u && we.swCookie <= kDpRxCount) {
                bool deliver = (we.errSrc == 2u && (we.reoErrCode == 0u || we.reoErrCode == 1u)) ||
                               (we.errSrc == 0u);
                if (deliver) {
                    dpProcessRxCookie(we.swCookie, delivered, false);
                } else {
                    if (undecrypted) wifiNoteUndecryptedCookie(we.swCookie);
                    rxdmaReplenishCookie(we.swCookie);
                }
            } else if (we.isLinkDesc && we.swCookie >= 1u && we.swCookie <= kWbmLinkCount) {
                bool deliver = (we.errSrc == 2u && (we.reoErrCode == 0u || we.reoErrCode == 1u)) ||
                               (we.errSrc == 0u);
                (void)dpDrainLinkDescChain(desc[0], desc[1], we.swCookie, deliver, false, delivered, nullptr, undecrypted);
            }
            r.tp = (r.tp + r.esz) % r.ringSizeWords;
            gWifi.dpRxRel++;
            cnt++;
        }
        if (cnt > 0u) srngWriteDoorbell(r, r.tp);
    }

    if (gWifi.rxdmaReplenished != prevRepl) rxdmaFlushHp();
    if (delivered > 0u && gWifi.cb.onFlushRx) gWifi.cb.onFlushRx();

    // Also reap TX completions
    if (gWifi.txLock) {
        IOLockLock(gWifi.txLock);
        dpReapTxCompLocked();
        IOLockUnlock(gWifi.txLock);
    }
    return delivered;
}

void wifiPaceWmiBootBurst() {
    if (!gWifi.disableCreditFlow && gWifi.wmiTxCredits == 0u) {
        for (uint32_t ms = 0; ms < 50u && gWifi.wmiTxCredits == 0u; ms += 2u) {
            wmiDrainEvents(8u, false);
            if (gWifi.wmiTxCredits == 0u) IOSleep(2);
        }
    }
}

// ---- Post-WMI_READY RF / Chainmask / TX-Power / ANI / Base-MAC setup (stock hdd_configure_cds + hdd_set_fw_params) ----
__attribute__((noinline))
bool wifiSetDbglogEnable(bool enable) {
    uint8_t buf[0x50u];
    uint32_t len = buildWmiDbglogCfgCmd(buf, 4u, enable ? 0xffffu : 0u);
    bool ok1 = wmiSendCmd(kWmiCmdDbglogCfg, buf, len);
    // "Off" keeps the error messages of one module, since those of all modules are about 1.4 events per second at idle. With
    // so little logged, the firmware can refuse WMI_WOW_ENABLE after the first WMI_VDEV_DOWN; wifiWowOpenLog() ends that.
    const uint32_t bmOff[2] = { 1u << kDbglogModuleWmi, 0u };
    const uint32_t bmOn[2]  = { 0xffffffffu, 0x1fu };
    len = buildWmiDbglogCfgCmd(buf, 5u, enable ? kDbglogVerbose : kDbglogError, enable ? bmOn : bmOff, 2u);
    bool ok2 = wmiSendCmd(kWmiCmdDbglogCfg, buf, len);
    if (ok1 && ok2) __atomic_store_n(&gWifi.dbglogEnabled, enable, __ATOMIC_RELEASE);
    return ok1 && ok2;
}

__attribute__((noinline))
bool wifiSetStaPowersave(bool enable) {
    if (enable) {
        static const struct { uint32_t id; uint32_t val; } kPsParams[] = {
            { 4u, 0u }, { 6u, 0u }, { 3u, 0xc8u }, { 0xdu, 1u },
            { 0xcu, 0u }, { 0u, 0u }, { 1u, 1u }, { 2u, 0u },
        };
        uint8_t pbuf[16];
        for (uint32_t i = 0; i < sizeof(kPsParams) / sizeof(kPsParams[0]); ++i) {
            uint32_t plen = buildWmiStaPsParamCmd(pbuf, 0u, kPsParams[i].id, kPsParams[i].val);
            if (!wmiSendCmd(kWmiCmdStaPowersaveParam, pbuf, plen)) return false;
        }
    }
    uint8_t mbuf[12];
    uint32_t mlen = buildWmiStaPsModeCmd(mbuf, 0u, enable ? 1u : 0u);
    bool ok = wmiSendCmd(kWmiCmdStaPowersaveMode, mbuf, mlen);
    if (ok) __atomic_store_n(&gWifi.staPsEnabled, enable, __ATOMIC_RELEASE);
    return ok;
}

__attribute__((noinline))
bool wifiSetStaKeepalive(uint32_t intervalSec) {
    if (intervalSec > 1000u) intervalSec = 1000u;
    uint8_t kbuf[40];
    uint32_t klen = buildWmiStaKeepaliveCmd(kbuf, 0u, 1u, intervalSec);
    return wmiSendCmd(kWmiCmdStaKeepalive, kbuf, klen);
}

__attribute__((noinline))
void wifiApplyPostConnectParams() {
    gWifi.quietWatch.linkUp(wifiNowMs(), gWifi.staTraffic);
    gWifi.saQuerySent = false;
    uint8_t wmmBuf[124];
    uint32_t wmmLen = buildWmiVdevSetWmmParamsCmd(wmmBuf, 0u);
    bool wmmOk = wmiSendCmd(kWmiCmdVdevSetWmmParams, wmmBuf, wmmLen);
    bool kaOk = wifiSetStaKeepalive(30u); // stock wifi_live_state.txt: gStaKeepAlivePeriod=30, Method=1 (NULL)
    // Wave 3A T3.2 E3-verified: auto-enable WCN7750 STA Power Save (200 ms inactivity timeout)
    // to eliminate ~124.5-151.7 mW med / ~274.9-378.1 mW mean lit-idle CAM overhead (runtime override: `s6 wifi ps off`).
    // With power save on, the firmware receives one beacon out of this many: 10 delays incoming packets by up to 1 s and
    // misses most broadcast (ARP, mDNS), 1 keeps the delay near one beacon period.
    (void)wmiSetVdevParam(kVdevParamListenInterval, 1u);
    const bool autoPs = __atomic_load_n(&gWifi.staPsAutoEnable, __ATOMIC_ACQUIRE);
    bool psOk = autoPs ? wifiSetStaPowersave(true) : false;
    sm8845_usbcon_printf("[wifi] post-connect params: wmm=%u keepalive(30s)=%u ps(auto=%u)=%u\r\n",
                         wmmOk ? 1u : 0u, kaOk ? 1u : 0u,
                         autoPs ? 1u : 0u, psOk ? 1u : 0u);
}

__attribute__((noinline))
void wifiSendPostReadyRfConfig() {
    // Wait briefly for Opd2515Ethernet to publish en0's MAC so BASE_MACADDR and VDEV 0 match BSD en0.
    uint8_t en0Mac[6] = {};
    for (uint32_t ms = 0; ms < 2000u; ms += 20u) {
        if (opd2515_ethernet_get_mac(en0Mac)) {
            if (memcmp(gWifi.macAddr, en0Mac, 6u) != 0) {
                memcpy(gWifi.macAddr, en0Mac, 6u);
                sm8845_usbcon_printf("[wifi] synced MAC with en0 -> %02x:%02x:%02x:%02x:%02x:%02x\r\n",
                                     en0Mac[0], en0Mac[1], en0Mac[2], en0Mac[3], en0Mac[4], en0Mac[5]);
            }
            break;
        }
        IOSleep(20);
    }

    uint8_t buf[16];
    uint32_t pdev = gWifi.vdevPdevId;
    // 1. WMI_PDEV_SET_BASE_MACADDR (0x400d, send_set_base_macaddr_indicate_cmd_tlv @ 0x5dd448)
    wifiPaceWmiBootBurst();
    uint32_t mlen = buildWmiPdevSetBaseMacaddrCmd(buf, pdev, gWifi.macAddr);
    (void)wmiSendCmd(kWmiCmdPdevSetBaseMacaddr, buf, mlen);

    // 2. PDEV params: ANI_ENABLE(0x25)=1, IDLE_PS(0x2c)=0, TXPOWER_LIMIT2G/5G(0x3/0x4)=20|0x100,
    //    and 2x2 chainmasks TX/RX + 2G/5G (0x1, 0x2, 0x48, 0x49, 0x4a, 0x4b = 3)
    static const struct { uint32_t id; uint32_t val; } kRfParams[] = {
        { 0x25u, 1u     }, // WMI_PDEV_PARAM_ANI_ENABLE
        { kWmiPdevParamIdlePs, 0u }, // WMI_PDEV_PARAM_IDLE_PS_CONFIG; on only while the system sleeps (wifiWowEnter)
        { 0x03u, 0x114u }, // WMI_PDEV_PARAM_TXPOWER_LIMIT2G (20 dBm | 0x100)
        { 0x04u, 0x114u }, // WMI_PDEV_PARAM_TXPOWER_LIMIT5G (20 dBm | 0x100)
        { 0x01u, 3u     }, // WMI_PDEV_PARAM_TX_CHAIN_MASK (2x2)
        { 0x02u, 3u     }, // WMI_PDEV_PARAM_RX_CHAIN_MASK (2x2)
        { 0x48u, 3u     }, // WMI_PDEV_PARAM_TX_CHAIN_MASK_2G
        { 0x49u, 3u     }, // WMI_PDEV_PARAM_RX_CHAIN_MASK_2G
        { 0x4au, 3u     }, // WMI_PDEV_PARAM_TX_CHAIN_MASK_5G
        { 0x4bu, 3u     }, // WMI_PDEV_PARAM_RX_CHAIN_MASK_5G
    };
    for (uint32_t i = 0; i < sizeof(kRfParams) / sizeof(kRfParams[0]); ++i) {
        wifiPaceWmiBootBurst();
        uint32_t plen = buildWmiPdevSetParamCmd(buf, pdev, kRfParams[i].id, kRfParams[i].val);
        (void)wmiSendCmd(kWmiCmdPdevSetParam, buf, plen);
    }

    // 3. Antenna mode (2x2) + Host Wakeup ind + SMP2P wlan_soc_wake (post-WMI_READY per stock ipc-logging-initial.txt:752)
    wifiPaceWmiBootBurst();
    uint32_t alen = buildWmiPdevSetAntennaModeCmd(buf, pdev, 2u, 2u);
    (void)wmiSendCmd(kWmiCmdPdevSetAntennaMode, buf, alen);
    wifiPaceWmiBootBurst();
    uint32_t wlen = buildWmiWowHostWakeupCmd(buf, false);
    (void)wmiSendCmd(kWmiCmdWowHostWakeup, buf, wlen);
    int wakeRc = -1;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        wakeRc = opd2515_wpss_smp2p_soc_wake(1);
        if (wakeRc == 0) break;
        sm8845_usbcon_printf("[wifi] WARNING: SMP2P soc_wake attempt %u failed rc=%d\r\n", attempt + 1u, wakeRc);
        IOSleep(200);
    }
    gWifi.lastSocWakeRc = wakeRc;
    wifiPaceWmiBootBurst();
    bool dbgOffOk = wifiSetDbglogEnable(false);
    IOSleep(20);
    wmiDrainEvents(16u, false);
    sm8845_usbcon_printf("[wifi] WMI post-READY RF cfg sent (baseMAC, chainmask 2x2 2G/5G, txpwr 0x114, ANI=1, ant 2x2, socWake=%d, dbglog=%s)\r\n",
                         wakeRc, dbgOffOk ? "off" : "err");
}

// ---- WMI Init + ScanChanList + VDEV Create + VDEV SetParam + DP Init ----
bool wifiRunWmiInitAndVdev() {
    if (!gWifi.htcReady && !wifiRunHtcHandshake()) return false;

    if (!gWifi.wmiSvcReady) {
        for (uint32_t ms = 0; ms < 3000u && !gWifi.wmiSvcReady; ms += 2u) {
            wmiProcessOneEvent(true);
            IOSleep(2);
        }
        if (!gWifi.wmiSvcReady) {
            sm8845_usbcon_printf("[wifi] WMI: TIMEOUT waiting for SERVICE_READY\r\n");
            wifiDumpCeRegs("wmi-svcrdy-timeout");
            return false;
        }
        for (uint32_t ms = 0; ms < 200u; ms += 2u) {
            wmiProcessOneEvent(true);
            IOSleep(2);
        }
    }

    if (!gWifi.wmiReady) {
        // Match stock cds_open -> dp_soc_init BEFORE WMI_INIT_CMDID:
        // Firmware 0xc0138a5c runs ONCE inside WMI_INIT_CMDID to scan WBM SRNG sizes and latch
        // 0x0b4014/0x0b4020/0x0b4030, and immediately prefetches WBM_IDLE_LINK into WBM2RXDMA_LINK!
        if (!wifiInitUmacDpRings()) {
            sm8845_usbcon_printf("[wifi] ERROR: wifiInitUmacDpRings failed\r\n");
            return false;
        }

        constexpr uint32_t kNumVdevs = 4u;
        constexpr uint32_t kNumPeers = 16u;
        gWifi.numChunks = 0u;
        gWifi.hostMemAllocOff = 0u;
        for (uint32_t i = 0; i < gWifi.numMemReqs && gWifi.numChunks < 16u; ++i) {
            const HostMemReq &req = gWifi.memReqs[i];
            uint32_t units = req.numUnits ? req.numUnits : 1u;
            if (req.numUnitInfo & 0x02u) units = kNumVdevs + 1u;
            if (req.numUnitInfo & 0x04u) units = kNumPeers + 1u;
            uint32_t totalBytes = req.unitSize * units;
            uint32_t allocBytes = (totalBytes + 4095u) & ~4095u;
            if (!totalBytes || gWifi.hostMemAllocOff + allocBytes > kHostMemPoolSz) continue;
            uint32_t off = kOffHostMemPool + gWifi.hostMemAllocOff;
            memset(gWifi.hw.dmaVa + off, 0, allocBytes);
            wifiCleanInvDcache(gWifi.hw.dmaVa + off, allocBytes);
            HostMemChunk &ch = gWifi.chunks[gWifi.numChunks++];
            ch.reqId = req.reqId; ch.iova = gWifi.hw.dmaIova + off; ch.size = totalBytes;
            gWifi.hostMemAllocOff += allocBytes;
        }

        // rxDecapMode = 2 (ETHERNET2_DIX) matching WCN7750 DP Ethernet decap
        uint32_t initLen = buildWmiInitCmd(
            gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf),
            gWifi.abiVer, gWifi.hasAbiVer, kNumVdevs, kNumPeers, 2u,
            gWifi.chunks, gWifi.numChunks);
        if (!initLen || !wmiSendCmd(kWmiCmdInit, gWifi.wmiTlvBuf, initLen)) return false;

        for (uint32_t ms = 0; ms < 4000u && !gWifi.wmiReady; ms += 2u) {
            wmiProcessOneEvent(true);
            IOSleep(2);
        }
        if (!gWifi.wmiReady) {
            sm8845_usbcon_printf("[wifi] WMI: TIMEOUT waiting for WMI_READY\r\n");
            wifiDumpCeRegs("wmi-ready-timeout");
            return false;
        }
    }

    // Send WMI_SCAN_CHAN_LIST_CMDID (0x3003) + stock RF/chainmask/TX-power/ANI/base-MAC config BEFORE first scan
    if (!gWifi.chanListSent) {
        wifiSendPostReadyRfConfig();
        uint32_t clLen = buildWmiScanChanListCmd(
            gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf),
            kDefaultScanFreqs, kDefaultScanFreqCount, gWifi.vdevPdevId, false);
        wifiPaceWmiBootBurst();
        if (clLen && wmiSendCmd(kWmiCmdScanChanList, gWifi.wmiTlvBuf, clLen)) {
            gWifi.chanListSent = true;
            sm8845_usbcon_printf("[wifi] WMI SCAN_CHAN_LIST sent (%u freqs, pdev=%u, %u B)\r\n",
                                 kDefaultScanFreqCount, gWifi.vdevPdevId, clLen);
            IOSleep(30);
            wmiDrainEvents(16u, false);
        } else {
            sm8845_usbcon_printf("[wifi] ERROR: WMI SCAN_CHAN_LIST send failed\r\n");
            return false;
        }
    }

    // Match stock cold-boot order (cds_open -> cds_pre_enable -> cds_enable/dp_soc_attach_target_wifi3 -> hdd_vdev_create):
    // Initialize DP/SRNG/HTT/MGMT_RX_SRNG BEFORE VDEV_CREATE and ANY active WMI_START_SCAN
    // (Boot #87 proved pre-DP active scan asserts in wal_tx_send @ 0xc02b8a8c:0xc02bd830, line#3373).
    if (!gWifi.dpReady) {
        if (!wifiInitDp()) {
            sm8845_usbcon_printf("[wifi] ERROR: wifiInitDp failed; refusing to attach half-initialized en0\r\n");
            return false;
        }
    }

    if (!gWifi.vdevCreated) {
        wifiPaceWmiBootBurst();
        uint8_t vbuf[0x5cu];
        uint32_t vlen = buildWmiVdevCreateCmd(vbuf, sizeof(vbuf), 0u, gWifi.macAddr, gWifi.vdevPdevId);
        if (!vlen || !wmiSendCmd(kWmiCmdVdevCreate, vbuf, vlen)) return false;

        // Configure Ethernet TX encap + RX decap & standard thresholds (fail if encap/decap cannot be sent)
        wifiPaceWmiBootBurst();
        if (!wmiSetVdevParam(kVdevParamTxEncapType, 2u)) return false;
        wifiPaceWmiBootBurst();
        if (!wmiSetVdevParam(kVdevParamRxDecapType, 2u)) return false;
        wifiPaceWmiBootBurst();
        (void)wmiSetVdevParam(kVdevParamNss, 2u);
        wifiPaceWmiBootBurst();
        (void)wmiSetVdevParam(kVdevParamRtsThres, 2347u);
        (void)wmiSetVdevParam(kVdevParamFragThres, 2346u);
        (void)wmiSetVdevParam(kVdevParamEnableRtsCts, 0u);
        gWifi.vdevCreated = true;
        IOSleep(30);
        wmiDrainEvents(16u, false);
        sm8845_usbcon_printf("[wifi] WMI VDEV 0 created (pdev=%u, encap/decap=ETH)\r\n", gWifi.vdevPdevId);
    }
    if (gWifi.staState == OPD_STA_OFF) gWifi.staState = OPD_STA_IDLE;
    return true;
}

// ---- Scan execution ----
bool wifiStartScanHwMulti(const uint8_t (*ssids)[32], const uint8_t *ssidLens, uint32_t numSsids,
                          bool wildcard, const uint32_t *freqs, uint32_t numFreqs,
                          bool passive = false, uint32_t requestSeq = 0) {
    if (!gWifi.vdevCreated && !wifiRunWmiInitAndVdev()) return false;
    if (!freqs || numFreqs == 0u) {
        freqs = kDefaultScanFreqs;
        numFreqs = kDefaultScanFreqCount;
    }
    if (numFreqs > 64u) numFreqs = 64u;

    uint32_t scanId = gWifi.scanIdSeq++;
    if (scanId == 0u) scanId = gWifi.scanIdSeq++;
    const bool connected = (gWifi.staState == OPD_STA_UP);
    IOLockLock(gWifi.lock);
    gWifi.scanCoverage.begin(freqs, numFreqs, (numSsids == 0u || wildcard) && !passive);
    gWifi.scanRefresh.begin(scanId);
    IOLockUnlock(gWifi.lock);
    gWifi.scanActive = true;
    gWifi.activeRequestSeq = requestSeq;
    gWifi.activeScanId = scanId;
    gWifi.scanDeadlineMs = wifiNowMs() + (connected ? 15000ULL : 5500ULL);
    if (gWifi.staState == OPD_STA_IDLE) gWifi.staState = OPD_STA_SCANNING;

    uint32_t len = buildWmiStartScanCmdMulti(
        gWifi.scanCmdBuf, sizeof(gWifi.scanCmdBuf),
        scanId, 0u, freqs, numFreqs, ssids, ssidLens, numSsids, wildcard, passive, connected);
    // Log submission attempts separately from START_FAILED and firmware acknowledgements.
    if (len) opd_wifi_fault_note(WF_WMI_SUBMIT, requestSeq, scanId, 0, rdLe32(gWifi.scanCmdBuf + 0x3c));
    if (connected && !passive && (gWifi.connScanLogCnt < 24u || gWifi.traceEvents || (numFreqs <= 3u))) {
        gWifi.connScanLogCnt++;
        const uint32_t dwellMs = (numFreqs > 0u && numFreqs <= 3u) ? 110u : 40u;
        sm8845_usbcon_printf("[wifi] scan start (connected): id=%u n=%u prio=1 dwell=%u ssids=%u wc=%u rest=50..100\r\n",
                             scanId, numFreqs, dwellMs, numSsids, wildcard ? 1u : 0u);
    }
    if (!len || !wmiSendCmd(kWmiCmdStartScan, gWifi.scanCmdBuf, len)) {
        opd_wifi_fault_note(WF_START_FAILED, requestSeq, scanId, 0, UINT32_MAX);
        IOLockLock(gWifi.lock);
        gWifi.scanCoverage.finish(false, 0);
        gWifi.scanRefresh.cancel();
        IOLockUnlock(gWifi.lock);
        gWifi.scanActive = false;
        gWifi.activeScanId = 0u;
        if (gWifi.staState == OPD_STA_SCANNING) gWifi.staState = OPD_STA_IDLE;
        return false;
    }
    return true;
}

bool wifiStartScanHw(const uint8_t *ssid, uint8_t ssidLen, const uint32_t *freqs, uint32_t numFreqs,
                     bool passive = false) {
    uint8_t oneSsid[1][32] = {};
    uint8_t oneLen[1] = {};
    uint32_t n = 0u;
    if (ssid && ssidLen > 0u && ssidLen <= 32u) {
        memcpy(oneSsid[0], ssid, ssidLen);
        oneLen[0] = ssidLen;
        n = 1u;
    }
    return wifiStartScanHwMulti(n ? oneSsid : nullptr, n ? oneLen : nullptr, n,
                                n == 0u, freqs, numFreqs, passive);
}

void wifiStopActiveScan(uint32_t waitMs) {
    if (!gWifi.scanActive) return;
    IOLockLock(gWifi.lock);
    gWifi.scanCoverage.finish(false, 0);
    gWifi.scanRefresh.cancel();
    IOLockUnlock(gWifi.lock);
    uint32_t sid = gWifi.activeScanId;
    if (sid != 0u && gWifi.htcReady) {
        uint8_t sbuf[0x18u];
        buildWmiStopScanCmd(sbuf, sid, 0u);
        (void)wmiSendCmd(kWmiCmdStopScan, sbuf, sizeof(sbuf));
        gWifi.scanStopSentCnt++;
        for (uint32_t ms = 0; ms < waitMs && gWifi.scanActive; ms += 5u) {
            wmiDrainEvents(16u, false);
            IOSleep(5);
        }
    }
    if (gWifi.scanActive) {
        gWifi.scanActive = false;
        gWifi.activeScanId = 0u;
        if (gWifi.staState == OPD_STA_SCANNING) gWifi.staState = OPD_STA_IDLE;
        __atomic_fetch_add(&gWifi.scanDoneSeq, 1u, __ATOMIC_RELEASE);
        if (gWifi.cb.onScanDone) gWifi.cb.onScanDone(false);
    }
}

// ---- Peer REO RX Reorder Queue Setup (WMI 0x6026, hal_reo_qdesc_setup_be @ 0x423030) ----
// Keep queue preparation and the 15-entry WMI array in separate frames.
__attribute__((noinline))
void wifiSendReoTids(uint32_t vdev, const uint8_t mac[6], const uint64_t iovas[15]) {
    PeerReoQueueParam tids[15];
    for (uint16_t t = 1; t <= 15; ++t) {
        tids[t - 1u] = { t, iovas[t - 1u], t, 1u, 1u };
    }
    uint32_t len = buildWmiPeerMultiReoSetupCmd(gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), vdev, mac, tids, 15u);
    if (len) (void)wmiSendCmd(kWmiCmdPeerMultiReoSetup, gWifi.wmiTlvBuf, len);
}

__attribute__((noinline))
void wifiSetupPeerReoQueues() {
    // Allocate 17 non-overlapping descriptors (TID 16 + TID 0..15) from staReoPool so
    // WCN7750 REO never reuses a stale cached queue descriptor across joins.
    if (gWifi.staReoPool.capacity == 0u) gWifi.staReoPool.init(kFreshReoBase, kFreshReoStride, kFreshReoCount);
    gWifi.staReoPool.releaseAll();

    // 1. TID 16 (non-QoS, 128 B in 512 B slot)
    const uint32_t tid16Off = gWifi.staReoPool.allocForTid(16u);
    if (!tid16Off || tid16Off + kFreshReoStride > gWifi.hw.dmaSize) return;
    encodeReoQdescBe(reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + tid16Off), 16u, 1u, 0u);
    wifiCleanInvDcache(gWifi.hw.dmaVa + tid16Off, kFreshReoStride);
    PeerReoQueueParam tid16 = { 16u, gWifi.hw.dmaIova + tid16Off, 16u, 1u, 1u };

    // 2. TID 0 (512 B)
    const uint32_t tid0Off = gWifi.staReoPool.allocForTid(0u);
    if (!tid0Off || tid0Off + kFreshReoStride > gWifi.hw.dmaSize) return;
    encodeReoQdescBe(reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + tid0Off), 0u, 1u, 0u);
    wifiCleanInvDcache(gWifi.hw.dmaVa + tid0Off, kFreshReoStride);
    PeerReoQueueParam tid0 = { 0u, gWifi.hw.dmaIova + tid0Off, 0u, 1u, 1u };

    // 3. TIDs 1..15 (15 * 512 B)
    uint64_t iovas[15];
    for (uint32_t t = 1u; t <= 15u; ++t) {
        const uint32_t tOff = gWifi.staReoPool.allocForTid(t);
        if (!tOff || tOff + kFreshReoStride > gWifi.hw.dmaSize) return;
        encodeReoQdescBe(reinterpret_cast<uint32_t *>(gWifi.hw.dmaVa + tOff), t, 1u, 0u);
        wifiCleanInvDcache(gWifi.hw.dmaVa + tOff, kFreshReoStride);
        iovas[t - 1u] = gWifi.hw.dmaIova + tOff;
    }

    uint8_t rbuf[0x18u];
    uint32_t rlen = buildWmiPeerSetParamCmd(rbuf, 0u, gWifi.connBssid, kPeerParamDefaultRouting, kPeerDefaultRoutingSw1Hash);
    bool routeOk = (rlen > 0u) && wmiSendCmd(kWmiCmdPeerSetParam, rbuf, rlen);

    uint32_t len = buildWmiPeerMultiReoSetupCmd(gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 0u, gWifi.connBssid, &tid16, 1u);
    if (len) (void)wmiSendCmd(kWmiCmdPeerMultiReoSetup, gWifi.wmiTlvBuf, len);
    len = buildWmiPeerMultiReoSetupCmd(gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 0u, gWifi.connBssid, &tid0, 1u);
    if (len) (void)wmiSendCmd(kWmiCmdPeerMultiReoSetup, gWifi.wmiTlvBuf, len);
    wifiSendReoTids(0u, gWifi.connBssid, iovas);
    sm8845_usbcon_printf("[wifi] WMI PEER_MULTI_REO_SETUP (0x6026) sent for TID 16 + 0..15 (slot=%u/%u, defRoute=%u)\r\n",
                         gWifi.staReoPool.cursor, gWifi.staReoPool.capacity, routeOk ? 1u : 0u);
}

// ---- STA Disconnect & Connect ----
bool wifiSendMgmtFrameOnVdev(uint32_t vdevId, const uint8_t *frm, uint32_t frmLen, uint32_t freqMhz, bool isAwdl = false) {
    if (frmLen == 0u || frmLen > 2048u) return false;
    uint32_t rawSeq = gWifi.mgmtDescSeq++;
    uint32_t descId = isAwdl ? (0x8000u | (rawSeq & 0x7fffu)) : (rawSeq & 0x7fffu);
    uint32_t slot = rawSeq & (kMgmtTxBufCount - 1u);
    uint8_t *dmaVa = gWifi.hw.dmaVa + kOffMgmtTxBufs + static_cast<uint64_t>(slot) * 2048u;
    uint64_t dmaIova = gWifi.hw.dmaIova + kOffMgmtTxBufs + static_cast<uint64_t>(slot) * 2048u;
    memcpy(dmaVa, frm, frmLen);
    wifiCleanInvDcache(dmaVa, frmLen);

    uint32_t cmdLen = buildWmiMgmtTxCmd(
        gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), vdevId, descId, freqMhz, dmaIova, frm, frmLen);
    return cmdLen > 0u && wmiSendCmd(kWmiCmdMgmtTxSend, gWifi.wmiTlvBuf, cmdLen);
}

bool wifiSendMgmtFrame(const uint8_t *frm, uint32_t frmLen, uint32_t freqMhz) {
    return wifiSendMgmtFrameOnVdev(0u, frm, frmLen, freqMhz, false);
}

// ---- AWDL S1 Backend (vdev 1 = WMI_VDEV_TYPE_IBSS, strictly OFF at boot) ----
__attribute__((noinline))
bool wifiAwdlSendAction(uint8_t subtype) {
    if (!gWifi.awdlVdevUp) return false;
    uint64_t cntvct = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
    uint64_t nowTsf = gWifi.awdl.clock.calibrated ? gWifi.awdl.clock.nowTsfUs(cntvct) : (wifiNowMs() * 1000ULL);
    uint8_t curCh = opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz);
    if (!curCh) curCh = gWifi.awdl.masterChan;

    uint16_t awSeq = 0u, txDown = 0u, remAw = 0u;
    uint32_t phyTxUs = static_cast<uint32_t>(nowTsf);
    gWifi.awdl.computeSyncFields(nowTsf, &awSeq, &txDown, &remAw, &phyTxUs);
    gWifi.awdl.nextAwSeq = awSeq;

    auto &p = gWifi.awdlBuildTmp;
    memset(&p, 0, sizeof(p));
    p.subtype        = subtype;
    p.caps           = gWifi.awdlCaps;
    p.dstMac         = opd2515_awdl::kAwdlBcast;
    p.srcMac         = gWifi.awdlMac;
    p.bssid          = opd2515_awdl::kAwdlBssid;
    p.seq80211       = gWifi.awdl.tx80211Seq++;
    p.phyTxTimeUs    = phyTxUs;
    p.targetTxTimeUs = phyTxUs;
    p.masterChan     = curCh;
    p.nextAwChan     = curCh;
    p.txDownCounter  = txDown;
    p.remainingAwLen = remAw;
    p.nextAwSeq      = awSeq;
    // Advertise curCh across all 16 slots (OWL static-channel mode) so we 100% overlap every
    // peer's Ch 149 slots (e.g. macOS 27 [56,0,149,0,0,149,0,0,6,0,149,0,0,149,0,0]) and never expire!
    // While parked, only the visited slots are on curCh (awdlParkAdvert()).
    if (gWifi.awdlPark.parked) memcpy(p.chanSeq, gWifi.awdlParkAdvert, 16u);
    else memset(p.chanSeq, curCh, 16u);
    memcpy(p.topMaster, gWifi.awdl.topMaster, 6u);
    memcpy(p.syncAddr, gWifi.awdl.syncAddr, 6u);
    p.topMasterMetric = gWifi.awdl.topMasterMetric;
    p.selfMetric      = gWifi.awdl.selfMetric;
    p.distToMaster    = gWifi.awdl.distToMaster;
    p.masterCounter   = gWifi.awdl.masterCounter;
    p.country[0]      = gWifi.awdl.country[0];
    p.country[1]      = gWifi.awdl.country[1];
    // Snapshot service TLVs under lock so BOTH PSF and MIF carry the exact same TLV 0x06
    // (SUI + SSTH), preventing Apple IO80211AWDLPeer SUI N<->0 oscillation & service aging!
    uint16_t snapLen = 0u;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        snapLen = gWifi.awdlSvcTlvsLen;
        if (snapLen > sizeof(gWifi.awdlSvcTlvsSnap)) snapLen = sizeof(gWifi.awdlSvcTlvsSnap);
        if (snapLen > 0u) memcpy(gWifi.awdlSvcTlvsSnap, gWifi.awdlSvcTlvs, snapLen);
        IOLockUnlock(gWifi.lock);
    }
    if (snapLen > 0u) {
        const uint8_t *spVal = nullptr;
        uint16_t spLen = 0u;
        if (opd2515_awdl::findAwdlTlv(gWifi.awdlSvcTlvsSnap, snapLen,
                                      opd2515_awdl::kTlvServiceParams, &spVal, &spLen)) {
            p.serviceParamsVal = spVal;
            p.serviceParamsLen = spLen;
        }
        if (subtype == opd2515_awdl::kAwdlSubtypeMif) {
            p.extraTlvs    = gWifi.awdlSvcTlvsSnap;
            p.extraTlvsLen = snapLen;
        }
    }

    uint32_t flen = opd2515_awdl::buildAwdlActionFrame80211(gWifi.awdlTxFrameBuf, sizeof(gWifi.awdlTxFrameBuf), p);
    if (!flen) return false;
    bool ok = wifiSendMgmtFrameOnVdev(1u, gWifi.awdlTxFrameBuf, flen, gWifi.awdlFreqMhz, true);
    if (ok) {
        if (subtype == opd2515_awdl::kAwdlSubtypePsf) gWifi.awdl.txPsfTotal++;
        else if (subtype == opd2515_awdl::kAwdlSubtypeMif) gWifi.awdl.txMifTotal++;
    }
    return ok;
}

__attribute__((noinline))
bool wifiAwdlSendRawActionBody(const uint8_t dstMac[6], uint32_t freqMhz, const uint8_t *body, uint32_t bodyLen) {
    if (!gWifi.awdlVdevUp || !body || bodyLen < 16u || 24u + bodyLen > sizeof(gWifi.awdlTxFrameBuf)) return false;
    uint8_t *out = gWifi.awdlTxFrameBuf;
    memset(out, 0, 24u);
    out[0] = 0xd0u; // Management Action
    memcpy(out + 4u,  dstMac ? dstMac : opd2515_awdl::kAwdlBcast, 6u);
    memcpy(out + 10u, gWifi.awdlMac, 6u);
    memcpy(out + 16u, opd2515_awdl::kAwdlBssid, 6u);
    uint16_t seq = gWifi.awdl.tx80211Seq++;
    wrLe16(out + 22u, static_cast<uint16_t>((seq & 0x0fffu) << 4));
    memcpy(out + 24u, body, bodyLen);
    // Stamp current synchronized phyTxTime/targetTxTime if caller (e.g. IOCTL 120 unicast query) left them 0
    if (bodyLen >= 16u && rdLe32(out + 24u + 8u) == 0u && rdLe32(out + 24u + 12u) == 0u) {
        uint64_t cntvct = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        uint64_t nowTsf = gWifi.awdl.clock.calibrated ? gWifi.awdl.clock.nowTsfUs(cntvct) : (wifiNowMs() * 1000ULL);
        uint32_t phyTxUs = static_cast<uint32_t>(nowTsf);
        gWifi.awdl.computeSyncFields(nowTsf, nullptr, nullptr, nullptr, &phyTxUs);
        wrLe32(out + 24u + 8u, phyTxUs);
        wrLe32(out + 24u + 12u, phyTxUs);
    }
    uint32_t useFreq = freqMhz ? freqMhz : gWifi.awdlFreqMhz;
    bool ok = wifiSendMgmtFrameOnVdev(1u, out, 24u + bodyLen, useFreq, true);
    if (ok && bodyLen >= 7u) {
        if (body[6] == opd2515_awdl::kAwdlSubtypePsf) gWifi.awdl.txPsfTotal++;
        else if (body[6] == opd2515_awdl::kAwdlSubtypeMif) gWifi.awdl.txMifTotal++;
    }
    return ok;
}

__attribute__((noinline))
bool wifiAwdlSetupPeerReo(uint32_t slot, const uint8_t peerMac[6]) {
    if (slot >= kAwdlHwMaxPeers) return false;
    uint32_t baseOff = kOffAwdlReoQdescs + slot * kAwdlReoPeerStride;
    uint8_t *baseVa = gWifi.hw.dmaVa + baseOff;
    uint64_t baseIova = gWifi.hw.dmaIova + baseOff;
    uint32_t off = 0u;

    encodeReoQdescBe(reinterpret_cast<uint32_t *>(baseVa + off), 16u, 1u, 0u);
    PeerReoQueueParam tid16 = { 16u, baseIova + off, 16u, 1u, 1u };
    off += reoQdescSizeForTid(16u);

    encodeReoQdescBe(reinterpret_cast<uint32_t *>(baseVa + off), 0u, 1u, 0u);
    PeerReoQueueParam tid0 = { 0u, baseIova + off, 0u, 1u, 1u };
    off += reoQdescSizeForTid(0u);

    uint64_t iovas[15];
    for (uint32_t t = 1u; t <= 15u; ++t) {
        encodeReoQdescBe(reinterpret_cast<uint32_t *>(baseVa + off), t, 1u, 0u);
        iovas[t - 1u] = baseIova + off;
        off += reoQdescSizeForTid(t);
    }
    wifiCleanInvDcache(baseVa, off);

    uint32_t len = buildWmiPeerMultiReoSetupCmd(gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 1u, peerMac, &tid16, 1u);
    if (len) (void)wmiSendCmd(kWmiCmdPeerMultiReoSetup, gWifi.wmiTlvBuf, len);
    len = buildWmiPeerMultiReoSetupCmd(gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 1u, peerMac, &tid0, 1u);
    if (len) (void)wmiSendCmd(kWmiCmdPeerMultiReoSetup, gWifi.wmiTlvBuf, len);
    wifiSendReoTids(1u, peerMac, iovas);
    return true;
}

// Deletes the firmware peer in `slot`. The slot is free again only once the firmware has confirmed it: until then it may
// write received frames through the slot's reorder queues.
__attribute__((noinline))
bool wifiDeleteAwdlHwPeer(uint32_t slot) {
    auto &h = gWifi.awdlHwPeers[slot];
    if (h.state != opd2515_awdl::kAwdlHwLive) return h.state == opd2515_awdl::kAwdlHwFree;
    uint8_t dbuf[0x14u];
    buildWmiPeerDeleteCmd(dbuf, 1u, h.mac);
    gWifi.gotAwdlPeerDeleteResp = false;
    h.state = opd2515_awdl::kAwdlHwStuck;
    gWifi.awdlHwDeleting = slot;
    const bool sent = wmiSendCmd(kWmiCmdPeerDelete, dbuf, sizeof(dbuf));
    if (sent) gWifi.awdlAddba.forgetAll(h.mac);
    for (uint32_t ms = 0; sent && ms < 200u && !gWifi.gotAwdlPeerDeleteResp; ms += 5u) {
        wmiDrainEvents(8u, false);
        IOSleep(5);
    }
    gWifi.awdlHwDeleting = kAwdlHwMaxPeers;
    if (gWifi.gotAwdlPeerDeleteResp) {
        h = {};
        return true;
    }
    if (!sent) {
        h.state = opd2515_awdl::kAwdlHwLive;
        return false;
    }
    gWifi.awdlHwDelTimeouts++;
    sm8845_usbcon_printf("[awdl] HW peer[%u] delete not confirmed, slot held back (#%u)\r\n", slot, gWifi.awdlHwDelTimeouts);
    return false;
}

void wifiAwdlHwPeerRetryLater(const uint8_t mac[6]) {
    if (auto *p = gWifi.awdl.findPeer(mac)) p->hwRetryMs = wifiNowMs() + opd2515_awdl::kAwdlHwRetryMs;
}

__attribute__((noinline))
void wifiEnsureAwdlHwPeerWorker(const uint8_t peerMac[6]) {
    if (!gWifi.awdlVdevUp || !peerMac) return;
    if ((peerMac[0] & 1u) != 0u || memcmp(peerMac, gWifi.awdlMac, 6u) == 0) return;
    const opd2515_awdl::AwdlHwPick pick = opd2515_awdl::pickAwdlHwSlot(
        gWifi.awdlHwPeers, kAwdlHwMaxPeers, gWifi.awdl.peers, opd2515_awdl::kAwdlMaxPeers, peerMac, wifiNowMs());
    if (pick.kind == opd2515_awdl::kAwdlHwHave) return;
    if (pick.kind == opd2515_awdl::kAwdlHwReject) {
        gWifi.awdlHwRejects++;
        return;
    }
    const uint32_t slot = pick.slot;
    if (pick.kind == opd2515_awdl::kAwdlHwEvict) {
        gWifi.awdlHwEvicts++;
        if (!wifiDeleteAwdlHwPeer(slot)) {
            wifiAwdlHwPeerRetryLater(peerMac);
            return;
        }
    }

    // 1. PEER_CREATE (vdev=1, peer_type=0 DEFAULT)
    gWifi.gotAwdlPeerCreateConf = false;
    gWifi.awdlPeerCreateStatus = 0xffu;
    uint8_t pbuf[0x2cu];
    buildWmiPeerCreateCmd(pbuf, 1u, peerMac, 0u);
    if (!wmiSendCmd(kWmiCmdPeerCreate, pbuf, sizeof(pbuf))) {
        wifiAwdlHwPeerRetryLater(peerMac);
        return;
    }
    for (uint32_t ms = 0; ms < 300u && !gWifi.gotAwdlPeerCreateConf; ms += 5u) {
        wmiDrainEvents(8u, false);
        IOSleep(5);
    }
    if (!gWifi.gotAwdlPeerCreateConf || gWifi.awdlPeerCreateStatus != 0u) {
        sm8845_usbcon_printf("[awdl] HW peer create fail %02x:%02x:%02x:%02x:%02x:%02x st=%u\r\n",
                             peerMac[0], peerMac[1], peerMac[2], peerMac[3], peerMac[4], peerMac[5],
                             gWifi.awdlPeerCreateStatus);
        if (!gWifi.gotAwdlPeerCreateConf) {
            // The peer may exist after all. It has no reorder queues yet, so the slot is free either way.
            uint8_t dbuf[0x14u];
            buildWmiPeerDeleteCmd(dbuf, 1u, peerMac);
            (void)wmiSendCmd(kWmiCmdPeerDelete, dbuf, sizeof(dbuf));
        }
        wifiAwdlHwPeerRetryLater(peerMac);
        return;
    }

    // 2. PEER_MULTI_REO_SETUP (TID 16 + 0..15). From here on a block-ack request from the peer finds its queues.
    (void)wifiAwdlSetupPeerReo(slot, peerMac);
    gWifi.awdlHwPeers[slot] = {};
    memcpy(gWifi.awdlHwPeers[slot].mac, peerMac, 6u);
    gWifi.awdlHwPeers[slot].state = opd2515_awdl::kAwdlHwLive;

    // 3. PEER_ASSOC (cleartext QoS/HT/VHT80 peer on vdev 1 — exact stock seq 954 VHT80 params)
    gWifi.gotAwdlPeerAssocConf = false;
    gWifi.awdlPeerAssocStatus = 0xffu;
    const bool peer5g = (gWifi.awdlFreqMhz >= 5000u);
    const bool peerVht80 = peer5g && gWifi.awdlVht80;
    uint32_t alen = buildWmiPeerAssocCmd(
        gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 1u, peerMac,
        static_cast<uint16_t>(slot + 1u), 0x0421u, peer5g, false, true, peerVht80);
    if (alen && wmiSendCmd(kWmiCmdPeerAssoc, gWifi.wmiTlvBuf, alen)) {
        for (uint32_t ms = 0; ms < 300u && !gWifi.gotAwdlPeerAssocConf; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
    }

    // 4. PEER_SET_PARAM(AUTHORIZE = 1)
    uint8_t sbuf[0x18u];
    uint32_t slen = buildWmiPeerSetParamCmd(sbuf, 1u, peerMac, kPeerParamAuthorize, 1u);
    (void)wmiSendCmd(kWmiCmdPeerSetParam, sbuf, slen);
    gWifi.awdlHwPeers[slot].ready = true;

    sm8845_usbcon_printf("[awdl] HW peer[%u] READY %02x:%02x:%02x:%02x:%02x:%02x (assoc=%u vht80=%u)\r\n",
                         slot, peerMac[0], peerMac[1], peerMac[2], peerMac[3], peerMac[4], peerMac[5],
                         gWifi.awdlPeerAssocStatus, peerVht80 ? 1u : 0u);
}

__attribute__((noinline))
void wifiDeleteAllAwdlHwPeers() {
    for (uint32_t i = 0; i < kAwdlHwMaxPeers; ++i) (void)wifiDeleteAwdlHwPeer(i);
    if (!gWifi.txLock) return;
    IOLockLock(gWifi.txLock);
    gWifi.awdlPeerFail.resetAll();
    IOLockUnlock(gWifi.txLock);
}

bool wifiAwdlHasFreeOffchanSlot() {
    for (uint32_t i = 0; i < kAwdlOffchanBufCount; ++i) {
        if (!gWifi.awdlOffSlotBusy[i]) return true;
    }
    return false;
}

__attribute__((noinline))
bool wifiTxAwdlRawOffchan(const uint8_t *rawFrm, uint32_t rawLen, uint32_t rate = 0u, uint32_t *outDescId = nullptr) {
    if (!gWifi.awdlVdevUp || !rawFrm || rawLen < opd2515_awdl::kAwdlRawDataHdrLen || rawLen > opd2515_awdl::kAwdlUniScratch) return false;
    uint64_t nowMs = wifiNowMs();
    for (uint32_t i = 0; i < kAwdlOffchanBufCount; ++i) {
        if (gWifi.awdlOffSlotBusy[i] && nowMs >= gWifi.awdlOffSlotSentMs[i] &&
            (nowMs - gWifi.awdlOffSlotSentMs[i]) >= 2000u) {
            gWifi.awdlOffSlotBusy[i] = false;
        }
    }
    uint32_t seq = gWifi.awdlOffchanSeq++;
    uint32_t slot = kAwdlOffchanBufCount;
    for (uint32_t i = 0; i < kAwdlOffchanBufCount; ++i) {
        uint32_t cand = (seq + i) & (kAwdlOffchanBufCount - 1u);
        if (!gWifi.awdlOffSlotBusy[cand]) {
            slot = cand;
            break;
        }
    }
    if (slot >= kAwdlOffchanBufCount) return false;
    uint32_t longBuf = 0u;
    if (rawLen > 1600u) {
        uint32_t taken = 0u;
        for (uint32_t i = 0; i < kAwdlOffchanBufCount; ++i) {
            if (gWifi.awdlOffSlotBusy[i] && gWifi.awdlOffSlotLong[i] != 0u) taken |= 1u << gWifi.awdlOffSlotLong[i];
        }
        for (longBuf = 1u; (taken & (1u << longBuf)) != 0u;) ++longBuf;
        if (longBuf > kAwdlLongTxCount) return false; // the caller keeps the frames and tries again
    }

    uint32_t descId = 0x4000u | ((seq & 0x1ffu) << 5) | (slot & (kAwdlOffchanBufCount - 1u));
    gWifi.awdlOffSlotBusy[slot] = true;
    gWifi.awdlOffSlotDescId[slot] = descId;
    gWifi.awdlOffSlotSentMs[slot] = nowMs;
    gWifi.awdlOffSlotLong[slot] = static_cast<uint8_t>(longBuf);

    const uint64_t dmaOff = longBuf ? kOffAwdlLongTxBufs + static_cast<uint64_t>(longBuf - 1u) * kAwdlLongTxStride
                                    : kOffAwdlOffchanTxBufs + static_cast<uint64_t>(slot) * 2048u;
    uint8_t *dmaVa = gWifi.hw.dmaVa + dmaOff;
    uint64_t dmaIova = gWifi.hw.dmaIova + dmaOff;
    memcpy(dmaVa, rawFrm, rawLen);
    wifiCleanInvDcache(dmaVa, rawLen);
    uint32_t cmdLen = buildWmiOffchanDataTxCmd(
        gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 1u, descId,
        gWifi.awdlFreqMhz, dmaIova, rawFrm, rawLen, rate);
    bool ok = cmdLen > 0u && wmiSendCmd(kWmiCmdOffchanDataTxSend, gWifi.wmiTlvBuf, cmdLen);
    if (ok) {
        gWifi.awdl.txDataTotal++;
        if (outDescId) *outDescId = descId;
    } else {
        gWifi.awdlOffSlotBusy[slot] = false;
    }
    return ok;
}

// `outDescId`: the frame belongs to AwdlUniQueue, which gets a report with this id. Such a frame can be an A-MSDU, which fills
// the buffers of two neighbouring slots.
__attribute__((noinline))
int wifiTxAwdlRawTcl(const uint8_t *rawFrm, uint32_t rawLen, uint32_t *outDescId = nullptr) {
    if (!gWifi.dpReady || !gWifi.awdlVdevUp) return ENETDOWN;
    if (!rawFrm || rawLen < opd2515_awdl::kAwdlRawDataHdrLen ||
        rawLen > (outDescId ? opd2515_awdl::kAwdlRingScratch : 1600u)) return EINVAL;
    static_assert(opd2515_awdl::kAwdlRingScratch <= 2u * kDpBufStride, "an A-MSDU fits in two slots");
    const bool pair = rawLen > kDpBufStride;

    wifiEnsureLocks();
    IOLockLock(gWifi.txLock);
    if (recovering() || !gWifi.dpReady || ringFaulted() || gWifi.awdlRingHeld) {
        IOLockUnlock(gWifi.txLock);
        return ENETDOWN;
    }
    dpReapTxCompLocked();

    const uint32_t slot = gWifi.txSlots.find(pair);
    if (slot >= kDpTxCount) {
        gWifi.dpTxDrop++;
        IOLockUnlock(gWifi.txLock);
        return ENOBUFS;
    }

    uint32_t nextHp = (gWifi.dpTcl0.hp + gWifi.dpTcl0.esz) % gWifi.dpTcl0.ringSizeWords;
    wifiCleanInvDcache(gWifi.dpTcl0.hwPtrVa, 64u);
    const uint32_t dmaTp = *gWifi.dpTcl0.hwPtrVa;
    uint32_t tclTp = dmaTp;
    if (nextHp == tclTp) tclTp = barRd32(gWifi.barVa, gWifi.dpTcl0.r2 + 4u);
    if (!validTxTail(gWifi.dpTcl0, dmaTp, nextHp == dmaTp, tclTp) || nextHp == tclTp) {
        gWifi.dpTxDrop++;
        IOLockUnlock(gWifi.txLock);
        return ENOBUFS;
    }

    const uint32_t reportId = gWifi.txSlots.take(slot, true, pair, outDescId != nullptr);
    if (outDescId) *outDescId = reportId;
    gWifi.awdlRecentTx.note(rawFrm + 4u, wifiNowMs());
    gWifi.awdlPaths.sent(rawFrm + 4u, wifiNowMs());
    uint8_t *bufVa   = gWifi.hw.dmaVa + kOffDpTxBufs + static_cast<uint64_t>(slot) * kDpBufStride;
    uint64_t bufIova = gWifi.hw.dmaIova + kOffDpTxBufs + static_cast<uint64_t>(slot) * kDpBufStride;
    memcpy(bufVa, rawFrm, rawLen);
    wifiCleanInvDcache(bufVa, rawLen);

    uint32_t *desc = reinterpret_cast<uint32_t *>(gWifi.dpTcl0.ringVa) + gWifi.dpTcl0.hp;
    // vdevId = 1 (AWDL AP/RAW), bankId = 1 (TCL Bank 1 = RAW encap_type=0)
    encodeTclDataCmd(desc, bufIova, slot + 1u, static_cast<uint16_t>(rawLen), 1u, 1u, false);
    wifiCleanInvDcache(desc, 32u);

    gWifi.dpTcl0.hp = nextHp;
    srngWriteDoorbell(gWifi.dpTcl0, gWifi.dpTcl0.hp);
    gWifi.dpTxOk++;
    gWifi.awdl.txDataTotal++;
    IOLockUnlock(gWifi.txLock);
    return 0;
}

// Frees every frame of the cross-channel unicast queue, or only those whose report is outstanding.
__attribute__((noinline))
void wifiAwdlUniClear(bool sentOnly) {
    if (!gWifi.lock) return; // nothing is queued without the lock
    IOLockLock(gWifi.lock);
    while (uint8_t *frame = sentOnly ? gWifi.awdlUni.abandonSent() : gWifi.awdlUni.takeAny()) {
        IOFreeData(frame, kAwdlRawBufBytes);
    }
    IOLockUnlock(gWifi.lock);
}

// Worker thread: hands the reports of ring frames to the queue.
__attribute__((noinline))
void wifiAwdlRingReports() {
    if (!gWifi.lock || !gWifi.txLock) return;
    while (gWifi.awdlRingRep.pending()) {
        TxReport r = {};
        IOLockLock(gWifi.txLock);
        const bool have = gWifi.awdlRingRep.pop(&r);
        IOLockUnlock(gWifi.txLock);
        if (!have) return;
        uint64_t cntvct = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        const uint64_t waitedUs = wifiNowUs() - r.us;
        uint8_t *done[2] = {};
        IOLockLock(gWifi.lock);
        const uint32_t n = gWifi.awdlUni.ringReport(r.id, r.reason == 0u, r.source == kTxReleaseTqm && r.reason == kTqmReasonAged,
                                                    gWifi.awdl, wifiNowMs(), r.us, gWifi.awdl.clock.nowTsfUs(cntvct) - waitedUs, done);
        IOLockUnlock(gWifi.lock);
        for (uint32_t i = 0u; i < n; ++i) IOFreeData(done[i], kAwdlRawBufBytes);
    }
}

__attribute__((noinline))
void wifiAwdlUniRestarted() {
    if (!gWifi.lock || !gWifi.txLock) return; // nothing is queued without the locks
    struct {
        void lock() { IOLockLock(gWifi.lock); }
        void unlock() { IOLockUnlock(gWifi.lock); }
        void free(uint8_t *frm) { IOFreeData(frm, kAwdlRawBufBytes); }
        void sleepMs(uint32_t ms) { IOSleep(ms); }
        void collect() {
            IOLockLock(gWifi.txLock);
            dpReapTxCompLocked();
            IOLockUnlock(gWifi.txLock);
            wifiAwdlRingReports();
        }
    } io;
    opd2515_awdl::awdlUniRestarted(gWifi.awdlUni, gWifi.awdlDataTxMode == kAwdlTxModeRing, io);
}

// Where frames for the ring are: learned absence, frames handed over, reports by reason, and why the ring is not used.
__attribute__((noinline))
void wifiAwdlDumpRing() {
    const auto &q = gWifi.awdlUni;
    const auto &w = q.away;
    const auto &r = q.ringStats;
    uint32_t off = 0u;
    const uint64_t now = wifiNowMs();
    for (const auto &f : q.flows) off += f.frames != 0u && f.health.off(now) ? 1u : 0u;
    sm8845_usbcon_printf("[awdl] self away: known=%u from=%u len=%u of 100 TU samples=%u/%u learned=%u moved=%u forgot=%u\r\n",
                         w.known ? 1u : 0u, w.startTu, w.lenTu, w.samples, w.periods, w.learned, w.moved, w.forgot);
    for (uint32_t c = 0u; c < 2u; ++c) {
        const auto &n = c == 0u ? w.seenOn : w.seenOff;
        sm8845_usbcon_printf("[awdl] seen on %s per 5 TU:", c == 0u ? "awdl" : "en0 ");
        for (uint32_t i = 0u; i < sizeof(n) / sizeof(n[0]); ++i) sm8845_usbcon_printf(" %u", n[i]);
        sm8845_usbcon_printf("\r\n");
    }
    sm8845_usbcon_printf("[awdl] ring: sent=%u ok=%u fail=%u lost=%u late=%u amsdu=%u air=%u frame=%u us leaves=%u leftover=%u slots=%u/%u repLost=%u\r\n",
                         r.sent, r.ok, r.fail, r.lost, r.late, r.joined, q.ringInFlight, q.ringFrameUs, r.leaves, r.leftover,
                         gWifi.txSlots.awdlBusy(), gWifi.txSlots.held, gWifi.awdlRingRep.lost);
    sm8845_usbcon_printf("[awdl] ring off: now=%u fails=%u aged=%u overdue=%u mgmt=%u kickout=%u | refusing=%u kicked=%u dead=%u rebuilt=%u (longest %u ms) en0ps=%u\r\n",
                         off, r.stops[opd2515_awdl::kAwdlRingFails], r.stops[opd2515_awdl::kAwdlRingAged],
                         r.stops[opd2515_awdl::kAwdlRingOverdue], r.stops[opd2515_awdl::kAwdlRingMgmt],
                         r.stops[opd2515_awdl::kAwdlRingKickout], q.sick ? 1u : 0u, gWifi.awdlKickoutCount, q.stats.dead,
                         gWifi.awdlHwRebuilds, gWifi.awdlRebuildLongMs,
                         __atomic_load_n(&gWifi.staPsEnabled, __ATOMIC_RELAXED) ? 1u : 0u);
    for (uint32_t k = 0u; k < 2u; ++k) {
        const uint32_t *c = gWifi.awdlTxFormat.reason[k];
        sm8845_usbcon_printf("[awdl] ring reasons 0-7,more %s: %u %u %u %u %u %u %u %u %u\r\n", k == 0u ? "tqm" : "fw ", c[0], c[1], c[2],
                             c[3], c[4], c[5], c[6], c[7], c[8] + c[9] + c[10] + c[11] + c[12] + c[13] + c[14] + c[15]);
    }
}

// `txmode 4`: what became of the frames, and how the hardware sent them.
__attribute__((noinline))
void wifiAwdlDumpDirect() {
    const TxFormatMeter &t = gWifi.awdlTxFormat;
    const uint32_t hw = t.reason[0][0] + t.reason[0][opd2515_awdl::kAwdlTxNotAcked];
    sm8845_usbcon_printf("[awdl] ring direct: slots=%u of %u waiting=%u late=%u moved=%u rcReset=%u | sends per frame=%u.%02u\r\n",
                         gWifi.txSlots.ours, kAwdlDirectSlots, gWifi.awdlDefer.count, gWifi.awdlDeferLate, gWifi.awdlDeferMoved,
                         gWifi.awdlRcResets, hw ? t.sends / hw : 0u, hw ? t.sends % hw * 100u / hw : 0u);
    sm8845_usbcon_printf("[awdl] ring tx rate: known=%u bw(20=%u 40=%u 80=%u 160=%u) vht20 mcs0=%u\r\n", t.rated, t.bw[0], t.bw[1], t.bw[2],
                         t.bw[3], t.lowest);
    sm8845_usbcon_printf("[awdl] ring tx 11a,b,n,ac,ax: %u %u %u %u %u mcs:", t.phy[0], t.phy[1], t.phy[2], t.phy[3], t.phy[4]);
    for (uint32_t n : t.mcs) sm8845_usbcon_printf(" %u", n);
    sm8845_usbcon_printf("\r\n");
}

// Worker thread, once per round: what the queue has to know about the interface.
__attribute__((noinline))
void wifiAwdlUniState() {
    if (!gWifi.lock) return;
    const bool cross = gWifi.staState == OPD_STA_UP && wifiAwdlCrossChan();
    uint32_t bssid = 0u;
    memcpy(&bssid, gWifi.connBssid + 2u, 4u);
    IOLockLock(gWifi.lock);
    auto &q = gWifi.awdlUni;
    q.ringOn = gWifi.awdlDataTxMode == kAwdlTxModeRing;
    q.away.bind(cross ? gWifi.connFreqMhz : 0u, gWifi.awdlFreqMhz, bssid,
                gWifi.awdlStartCount, gWifi.awdlRecoverCount, gWifi.awdl.tsfJumps);
    q.setSick(gWifi.awdlMgmt.refused >= 3u, wifiNowMs());
    uint32_t stops = 0u;
    for (uint32_t n : q.ringStats.stops) stops += n;
    IOLockUnlock(gWifi.lock);
    if (stops < gWifi.awdlRingStopsLogged) gWifi.awdlRingStopsLogged = stops; // `tune clear`
    if (stops != gWifi.awdlRingStopsLogged) {
        gWifi.awdlRingStopsLogged = stops;
        if (stops <= 32u) wifiAwdlDumpRing();
    }
}

// Whether frames for `mac` wait in the queue or went on the ring a moment ago.
__attribute__((noinline))
bool wifiAwdlHasDataFor(const uint8_t *mac) {
    if (!gWifi.lock || !gWifi.txLock) return false;
    IOLockLock(gWifi.txLock);
    const bool recent = gWifi.awdlRecentTx.has(mac, wifiNowMs());
    IOLockUnlock(gWifi.txLock);
    if (recent) return true;
    IOLockLock(gWifi.lock);
    const bool waits = gWifi.awdlUni.waiting(mac) || (gWifi.awdlDataTxMode == kAwdlTxModeDirect && gWifi.awdlDefer.waiting(mac));
    IOLockUnlock(gWifi.lock);
    return waits;
}

// Worker thread, `txmode 4`: marks the peer of a device that no longer acknowledges anything, for wifiAwdlRebuildKicked(). See
// AwdlTclPeerFailTracker.
__attribute__((noinline))
void wifiAwdlCheckRateCtrl(uint64_t nowMs) {
    if (gWifi.awdlDataTxMode != kAwdlTxModeDirect || !gWifi.txLock || !gWifi.lock) return;
    IOLockLock(gWifi.txLock);
    dpReapTxCompLocked();
    const uint32_t n = gWifi.awdlPeerFail.copyCandidates(nowMs, gWifi.awdlRcCand, opd2515_awdl::AwdlTclPeerFailTracker::kMaxTracked);
    IOLockUnlock(gWifi.txLock);
    const uint8_t chan = opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz);
    for (uint32_t i = 0u; i < n; ++i) {
        const auto &c = gWifi.awdlRcCand[i];
        IOLockLock(gWifi.lock);
        auto *h = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, c.mac);
        auto *p = gWifi.awdl.findPeer(c.mac);
        const bool gone = !h || !p;
        const uint64_t heardMs = !p ? 0u : p->lastUnicastMs > p->lastSeenMs ? p->lastUnicastMs : p->lastSeenMs;
        const bool reset = !gone && !h->kicked &&
                           opd2515_awdl::awdlShouldResetPeerRateCtrl(c, nowMs, heardMs, gWifi.awdl.isSparse(c.mac, chan), p->rcResetMs);
        if (reset) {
            h->kicked = true; // from here on its frames take AwdlUniQueue
            p->rcResetMs = nowMs;
        }
        IOLockUnlock(gWifi.lock);
        if (gone) {
            IOLockLock(gWifi.txLock);
            gWifi.awdlPeerFail.clearPeer(c.mac);
            IOLockUnlock(gWifi.txLock);
        }
        if (reset && ++gWifi.awdlRcResets <= 32u) {
            sm8845_usbcon_printf("[awdl] %02x:%02x:%02x:%02x:%02x:%02x acknowledged none of %u frames in %u ms, HW peer to be rebuilt (#%u)\r\n",
                                 c.mac[0], c.mac[1], c.mac[2], c.mac[3], c.mac[4], c.mac[5], c.consecR2,
                                 static_cast<uint32_t>(c.lastR2Ms - c.firstR2Ms), gWifi.awdlRcResets);
        }
    }
}

// Worker thread, before a peer is deleted: gives the frames already on the ring up to 40 ms.
__attribute__((noinline))
void wifiAwdlRingSettle() {
    for (uint32_t ms = 0u; ms <= 40u; ms += 5u) {
        IOLockLock(gWifi.txLock);
        dpReapTxCompLocked();
        const uint32_t left = gWifi.txSlots.ours;
        IOLockUnlock(gWifi.txLock);
        if (left == 0u) return;
        IOSleep(5);
    }
}

// Worker thread: the failures of the old peer say nothing about the new one.
__attribute__((noinline))
void wifiAwdlForgetFails(const uint8_t *mac) {
    IOLockLock(gWifi.txLock);
    dpReapTxCompLocked();
    gWifi.awdlPeerFail.clearPeer(mac);
    IOLockUnlock(gWifi.txLock);
}

// Worker thread: rebuilds a peer after PEER_STA_KICKOUT, or when no frame reaches it on either path; see awdlHwKicked().
__attribute__((noinline))
void wifiAwdlRebuildKicked(bool ringInUse, uint64_t nowMs) {
    constexpr uint32_t kGapMs = 1500u;
    if (!ringInUse || (gWifi.awdlLastRebuildMs != 0u && nowMs < gWifi.awdlLastRebuildMs + kGapMs)) return;
    uint8_t mac[6];
    if (gWifi.lock && gWifi.awdlDataTxMode == kAwdlTxModeRing && __atomic_load_n(&gWifi.awdlUni.count, __ATOMIC_RELAXED) != 0u) {
        IOLockLock(gWifi.lock);
        const bool dead = gWifi.awdlUni.takeDead(gWifi.awdl, nowMs, mac);
        IOLockUnlock(gWifi.lock);
        if (dead) {
            auto *h = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, mac);
            if (h) h->kicked = true;
            if (gWifi.awdlUni.stats.dead <= 16u) {
                sm8845_usbcon_printf("[awdl] %02x:%02x:%02x:%02x:%02x:%02x not reached on either path, HW peer=%u\r\n",
                                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], h ? 1u : 0u);
            }
        }
    }
    const uint32_t slot = opd2515_awdl::awdlHwKicked(gWifi.awdlHwPeers, kAwdlHwMaxPeers, wifiAwdlHasDataFor);
    if (slot >= kAwdlHwMaxPeers || !opd2515_awdl::awdlHwMayDelete(gWifi.awdlHwPeers, kAwdlHwMaxPeers)) return;
    memcpy(mac, gWifi.awdlHwPeers[slot].mac, 6u);
    gWifi.awdlLastRebuildMs = nowMs;
    gWifi.awdlHwRebuilds++;
    const uint64_t startMs = wifiNowMs();
    const bool direct = gWifi.awdlDataTxMode == kAwdlTxModeDirect;
    if (direct) {
        // Another thread can have chosen the ring for this device just before the peer was marked.
        wifiAwdlHoldRing(true);
        wifiAwdlRingSettle();
    }
    const bool deleted = wifiDeleteAwdlHwPeer(slot);
    if (direct) {
        wifiAwdlForgetFails(mac);
        wifiAwdlHoldRing(false);
    }
    if (deleted) wifiEnsureAwdlHwPeerWorker(mac);
    const uint32_t tookMs = static_cast<uint32_t>(wifiNowMs() - startMs);
    if (tookMs > gWifi.awdlRebuildLongMs) gWifi.awdlRebuildLongMs = tookMs;
    const bool ok = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, mac) != nullptr;
    if (ok && gWifi.lock) {
        IOLockLock(gWifi.lock);
        gWifi.awdlUni.rebuilt(mac);
        IOLockUnlock(gWifi.lock);
    }
    if (gWifi.awdlHwRebuilds <= 32u) {
        sm8845_usbcon_printf("[awdl] HW peer[%u] rebuilt ok=%u in %u ms (#%u)\r\n", slot, ok ? 1u : 0u, tookMs, gWifi.awdlHwRebuilds);
    }
}

// Drops the cross-channel unicast frames that are past their deadline or whose report did not come.
__attribute__((noinline))
void wifiAwdlUniExpire() {
    if (!gWifi.lock || __atomic_load_n(&gWifi.awdlUni.count, __ATOMIC_RELAXED) == 0u) return;
    IOLockLock(gWifi.lock);
    while (uint8_t *late = gWifi.awdlUni.expire(wifiNowMs())) IOFreeData(late, kAwdlRawBufBytes);
    IOLockUnlock(gWifi.lock);
}

// Counts the time in which waiting frames are held back because the radio is busy with a scan or a join.
__attribute__((noinline))
void wifiAwdlUniPaused() {
    if (!gWifi.lock || __atomic_load_n(&gWifi.awdlUni.count, __ATOMIC_RELAXED) == 0u) return;
    IOLockLock(gWifi.lock);
    gWifi.awdlUni.meter.waitFor(opd2515_awdl::kAwdlUniPaused, wifiNowUs());
    IOLockUnlock(gWifi.lock);
}

struct AwdlUniIo {
    void lock() { IOLockLock(gWifi.lock); }
    void unlock() { IOLockUnlock(gWifi.lock); }
    uint64_t nowMs() { return wifiNowMs(); }
    uint64_t nowUs() { return wifiNowUs(); }
    uint64_t tsfUs() {
        uint64_t cntvct = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        return gWifi.awdl.clock.nowTsfUs(cntvct);
    }
    bool room() {
        if (!gWifi.disableCreditFlow && gWifi.wmiTxCredits < 1u) {
            wmiDrainEvents(8u, false);
            if (gWifi.wmiTxCredits < 1u) return false;
        }
        return ceTxFreeSlots(gWifi.ce3) >= 8u && wifiAwdlHasFreeOffchanSlot();
    }
    bool sendOffchan(const uint8_t *frm, uint32_t len, uint32_t rate, uint32_t *descId) {
        return wifiTxAwdlRawOffchan(frm, len, rate, descId);
    }
    bool ringPeer(const uint8_t *dst) {
        // The ring shares its TX slots with en0, and a frame that is never reported keeps its own.
        constexpr uint32_t kMaxHeld = 64u;
        if (__atomic_load_n(&gWifi.txSlots.held, __ATOMIC_RELAXED) >= kMaxHeld) return false;
        const auto *h = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, dst);
        return h && !h->kicked;
    }
    bool sendRing(const uint8_t *frm, uint32_t len, uint32_t *descId) {
        return wifiTxAwdlRawTcl(frm, len, reported ? descId : nullptr) == 0;
    }
    bool reported = false;
    void free(uint8_t *frm) { IOFreeData(frm, kAwdlRawBufBytes); }
};

// Says once that the queue returned to single frames at an OFDM rate; see AwdlFastTx.
__attribute__((noinline))
void wifiAwdlFastTell() {
    if (!gWifi.lock || !__atomic_load_n(&gWifi.awdlUni.fastTx.tell, __ATOMIC_RELAXED)) return;
    IOLockLock(gWifi.lock);
    gWifi.awdlUni.fastTx.tell = false;
    const opd2515_awdl::AwdlFastTx f = gWifi.awdlUni.fastTx;
    IOLockUnlock(gWifi.lock);
    sm8845_usbcon_printf("[awdl] fast tx off (%s): sent=%u ok=%u fail=%u noReport=%u; back to single frames at %u Mbit/s\r\n",
                         f.stop == opd2515_awdl::kAwdlFastRow ? "failures in a row" :
                         f.stop == opd2515_awdl::kAwdlFastWindow ? "too many failures" : "firmware stopped",
                         f.sent, f.ok, f.fail, f.noReport,
                         offchanRateFormat(gWifi.awdlUniRate) == kOffchanOfdm ? offchanRateMbps(gWifi.awdlUniRate) : opd2515_awdl::kAwdlUniOfdmMbps);
}

// Worker thread: sends ADDBA responses again that the other device did not acknowledge, while it is on the channel.
__attribute__((noinline))
void wifiAwdlAddbaResend(uint64_t nowMs) {
    if (!gWifi.awdlAddba.any()) return;
    uint64_t cntvct = 0u;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
    const uint64_t tsf = gWifi.awdl.clock.nowTsfUs(cntvct);
    const uint8_t chan = opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz);
    const auto agreed = [](const uint8_t *mac, uint8_t tid) {
        const auto *h = opd2515_awdl::awdlHwFindLive(gWifi.awdlHwPeers, kAwdlHwMaxPeers, mac);
        return h && ((h->baTids >> (tid & 15u)) & 1u) != 0u;
    };
    auto *r = gWifi.awdlAddba.next(nowMs, agreed, [&](const uint8_t *mac) { return gWifi.awdl.isPeerOnChanNow(mac, tsf, chan); });
    if (!r) return;
    uint8_t resp[56];
    const uint32_t len = opd2515_wpa2::buildAddbaRespFrame(resp, sizeof(resp), r->mac, gWifi.awdlMac, opd2515_awdl::kAwdlBssid,
                                                           gWifi.awdl.tx80211Seq++, r->token, r->status, r->tid, r->window);
    const uint32_t desc = 0x8000u | (gWifi.mgmtDescSeq & 0x7fffu);
    // resentAs() comes first: sending can already bring the report.
    const uint32_t tid = r->tid, token = r->token, status = r->status;
    gWifi.awdlAddba.resentAs(*r, desc);
    const uint32_t nth = r->resends;
    const bool ok = len > 0u && wifiSendMgmtFrameOnVdev(1u, resp, len, gWifi.awdlFreqMhz, true);
    if (!ok) (void)gWifi.awdlAddba.report(desc, 1u, nowMs);
    if (gWifi.awdlAddba.resent <= 32u) {
        sm8845_usbcon_printf("[awdl] ADDBA response again: tid=%u tok=%u status=%u #%u ok=%u\r\n", tid, token, status, nth, ok ? 1u : 0u);
    }
}

// Worker thread: sends the queued cross-channel unicast frames whose device listens now.
__attribute__((noinline))
void wifiAwdlUniRelease(bool offchan) {
    if (!gWifi.lock) return;
    // One more round after the last frame has left, so that the time from then on counts as idle.
    if (__atomic_load_n(&gWifi.awdlUni.count, __ATOMIC_RELAXED) == 0u &&
        gWifi.awdlUni.meter.waitKind == opd2515_awdl::kAwdlUniIdle) return;
    AwdlUniIo io;
    io.reported = offchan;
    IOLockLock(gWifi.lock);
    gWifi.awdlUni.autoOn = gWifi.awdlTxAuto;
    gWifi.awdlUni.wide = gWifi.awdlVht80;
    IOLockUnlock(gWifi.lock);
    opd2515_awdl::awdlUniPump(gWifi.awdlUni, gWifi.awdl, opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz),
                              gWifi.awdlVht80 ? gWifi.awdlUniRate : offchanRateAt20(gWifi.awdlUniRate),
                              offchan, gWifi.awdlDataTxMode == 1u || !gWifi.awdl.clock.calibrated, gWifi.awdlUniBuf, io);
}

__attribute__((noinline))
void wifiAwdlRequestTsf(uint32_t vdevId) {
    uint8_t buf[0x14u];
    uint32_t len = buildWmiVdevTsfTstampActionCmd(buf, vdevId, 4u);
    (void)wmiSendCmd(kWmiCmdVdevTsfTstampAction, buf, len);
}

// Last part of the stock teardown order (VDEV_STOP -> VDEV_DOWN -> PEER_DELETE -> VDEV_DELETE) for vdev 1. While vdev 1
// exists, even stopped, the firmware answers WMI_WOW_ENABLE with kHtcMsgSuspendNack and the Wi-Fi processor stays awake.
__attribute__((noinline))
bool wifiAwdlDeleteVdev() {
    if (!gWifi.awdlVdevCreated) return true;
    memset(gWifi.awdlOffSlotBusy, 0, sizeof(gWifi.awdlOffSlotBusy));
    wifiAwdlUniClear(true);
    if (gWifi.awdlBssPeerCreated) {
        gWifi.gotAwdlPeerDeleteResp = false;
        uint8_t pbuf[0x14u];
        buildWmiPeerDeleteCmd(pbuf, 1u, gWifi.awdlVdevMac);
        (void)wmiSendCmd(kWmiCmdPeerDelete, pbuf, sizeof(pbuf));
        for (uint32_t ms = 0; ms < 250u && !gWifi.gotAwdlPeerDeleteResp; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (!gWifi.gotAwdlPeerDeleteResp) {
            sm8845_usbcon_printf("[awdl] WARNING: VDEV 1 BSS PEER_DELETE timeout\r\n");
        }
        gWifi.awdlBssPeerCreated = false;
    }
    gWifi.gotAwdlVdevDeleteResp = false;
    uint8_t delBuf[8];
    buildWmiVdevDeleteCmd(delBuf, 1u);
    (void)wmiSendCmd(kWmiCmdVdevDelete, delBuf, sizeof(delBuf));
    for (uint32_t ms = 0; ms < 250u && !gWifi.gotAwdlVdevDeleteResp; ms += 5u) {
        wmiDrainEvents(8u, false);
        IOSleep(5);
    }
    if (!gWifi.gotAwdlVdevDeleteResp) {
        sm8845_usbcon_printf("[awdl] WARNING: VDEV 1 DELETE_RESP (0x5006) timeout; keeping vdev1 slot to avoid FW assert\r\n");
        return false;
    }
    gWifi.awdlVdevCreated = false;
    memset(gWifi.awdlVdevMac, 0, 6u);
    memset(gWifi.awdlHwPeers, 0, sizeof(gWifi.awdlHwPeers)); // its peers are gone with the vdev
    return true;
}

// Worker thread, with the interface up: sends the setting of `s6 wifi awdl nocabq` when the firmware does not have it. Tried
// again in the next round when the command did not go out.
__attribute__((noinline))
void wifiAwdlTellCabq() {
    auto &f = gWifi.awdlNoCabq;
    const uint8_t want = f.value();
    if (!f.due() || !wmiSetVdevParam(kVdevParamDisableCabq, want, 1u)) return;
    f.told = want;
    sm8845_usbcon_printf("[awdl] vdev 1 DISABLE_CABQ=%u sent\r\n", want);
}

// The frequency vdev 1 runs on: the station's while parked (see AwdlPark), the AWDL channel otherwise.
uint32_t wifiAwdlTargetMhz() {
    if (gWifi.awdlPark.parked && gWifi.connFreqMhz != 0u) return gWifi.connFreqMhz;
    return gWifi.awdlFreqMhz ? gWifi.awdlFreqMhz : 5745u;
}

// Center frequency for vdev 1, or 0 for 20 MHz. The firmware has stopped with "PCSS watchdog timeout PHY0 IU" with en0 on 5785 MHz
// and an 80 MHz awdl0 on 5745 MHz, so AWDL uses 20 MHz when the two are on different channels of one 80 MHz block.
uint32_t wifiAwdlCenterMhz(uint32_t freqMhz) {
    const uint32_t center = vht80CenterFreqMhz(freqMhz);
    const uint32_t sta = gWifi.staState >= OPD_STA_AUTH ? gWifi.connFreqMhz : 0u;
    return opd2515_awdl::awdlSharesBlock(freqMhz, center, sta, vht80CenterFreqMhz(sta)) ? 0u : center;
}

// Center frequency for vdev 1 parked on the station's channel, or 0 for 20 MHz: the width vdev 0 was started with, so that the
// firmware sees one channel for both. A 160 MHz station gets its primary 80 MHz, as VDEV_RESTART here carries no second center.
uint32_t wifiAwdlParkCenterMhz() {
    return gWifi.connBwMhz >= 80u ? vht80CenterFreqMhz(gWifi.connFreqMhz) : 0u;
}

__attribute__((noinline))
bool wifiAwdlDoStart(uint32_t freqMhz) {
    if (!gWifi.wmiReady || !gWifi.vdevCreated) {
        sm8845_usbcon_printf("[awdl] start refused: WMI/vdev0 not ready\r\n");
        return false;
    }
    if (!freqMhz) {
        if (gWifi.connFreqMhz == 5745u || gWifi.connFreqMhz == 5220u || gWifi.connFreqMhz == 2437u)
            freqMhz = gWifi.connFreqMhz;
        else
            freqMhz = 5745u; // CN primary social channel 149
    }
    if (opd2515_awdl::freqMhzToChan(freqMhz) == 0u) {
        sm8845_usbcon_printf("[awdl] invalid freq=%u MHz\r\n", freqMhz);
        return false;
    }

    // Only derive default AWDL MAC when none has been configured/rotated by wifip2pd!
    bool macZero = ((gWifi.awdlMac[0] | gWifi.awdlMac[1] | gWifi.awdlMac[2] |
                     gWifi.awdlMac[3] | gWifi.awdlMac[4] | gWifi.awdlMac[5]) == 0u);
    if (macZero) {
        opd2515_awdl::deriveAwdlMac(gWifi.macAddr, gWifi.awdlMac);
    }

    // If vdev 1 already exists with a different MAC (wifip2pd rotated random MAC!), teardown and recreate vdev 1
    // so WCN7750 HW RX filter & ACK match the rotated MAC and never diverge from awdl0 IPv6!
    if (gWifi.awdlVdevCreated && memcmp(gWifi.awdlVdevMac, gWifi.awdlMac, 6u) != 0) {
        sm8845_usbcon_printf("[awdl] rotating vdev 1 MAC %02x:%02x:%02x:%02x:%02x:%02x -> %02x:%02x:%02x:%02x:%02x:%02x\r\n",
                             gWifi.awdlVdevMac[0], gWifi.awdlVdevMac[1], gWifi.awdlVdevMac[2],
                             gWifi.awdlVdevMac[3], gWifi.awdlVdevMac[4], gWifi.awdlVdevMac[5],
                             gWifi.awdlMac[0], gWifi.awdlMac[1], gWifi.awdlMac[2],
                             gWifi.awdlMac[3], gWifi.awdlMac[4], gWifi.awdlMac[5]);
        wifiAwdlHoldRing(true);
        wifiDeleteAllAwdlHwPeers();
        // Stock teardown order: VDEV_STOP (wait 0x5002) -> VDEV_DOWN -> PEER_DELETE -> VDEV_DELETE
        if (gWifi.awdlVdevStarted) {
            gWifi.gotAwdlVdevStopped = false;
            uint8_t sbuf[0x0cu];
            buildWmiVdevStopCmd(sbuf, 1u);
            (void)wmiSendCmd(kWmiCmdVdevStop, sbuf, sizeof(sbuf));
            for (uint32_t ms = 0; ms < 250u && !gWifi.gotAwdlVdevStopped; ms += 5u) {
                wmiDrainEvents(8u, false);
                IOSleep(5);
            }
            if (!gWifi.gotAwdlVdevStopped) gWifi.awdlVdevStopTimeouts++;
            gWifi.awdlVdevStarted = false;
        }
        if (gWifi.awdlVdevUp) {
            uint8_t dbuf[8];
            buildWmiVdevDownCmd(dbuf, 1u);
            (void)wmiSendCmd(kWmiCmdVdevDown, dbuf, sizeof(dbuf));
            gWifi.awdlVdevUp = false;
        }
        gWifi.awdlAddba.forgetAll();
        if (gWifi.lock) {
            // awdlVdevUp is false, so no frame is added until the interface is up with the new address.
            IOLockLock(gWifi.lock);
            while (uint8_t *old = gWifi.awdlUni.takeOtherSource(gWifi.awdlMac)) IOFreeData(old, kAwdlRawBufBytes);
            gWifi.awdlDefer.clear(); // these have the old address too
            IOLockUnlock(gWifi.lock);
        }
        if (!wifiAwdlDeleteVdev()) return false;
    }

    char cc[3] = {'C', 'N', '\0'};
    if (gWifi.lastRegCc.alpha2[0] >= 'A' && gWifi.lastRegCc.alpha2[0] <= 'Z' &&
        gWifi.lastRegCc.alpha2[1] >= 'A' && gWifi.lastRegCc.alpha2[1] <= 'Z') {
        cc[0] = gWifi.lastRegCc.alpha2[0];
        cc[1] = gWifi.lastRegCc.alpha2[1];
    }
    if (!gWifi.awdlEnabled) {
        {
            AwdlStateGuard guard;
            gWifi.awdl.init(gWifi.awdlMac, cc, 60u);
        }
        gWifi.awdlRxLogged = 0u;
    } else {
        AwdlStateGuard guard;
        memcpy(gWifi.awdl.selfMac, gWifi.awdlMac, 6u);
        if (gWifi.awdl.isMaster) {
            memcpy(gWifi.awdl.topMaster, gWifi.awdlMac, 6u);
            memcpy(gWifi.awdl.syncAddr, gWifi.awdlMac, 6u);
        }
    }
    gWifi.awdlFreqMhz = freqMhz;

    // 1. Create vdev 1 = WMI_VDEV_TYPE_AP (1, beaconless RAW) — NEVER OCB (6) or IBSS (3)!
    static_assert(opd2515_awdl::isAllowedAwdlVdevType(opd2515_awdl::kWmiVdevTypeAp), "AP beaconless RAW only");
    if (!gWifi.awdlVdevCreated) {
        uint32_t vlen = buildWmiVdevCreateCmd(
            gWifi.awdlCmdScratch, sizeof(gWifi.awdlCmdScratch),
            1u, gWifi.awdlMac, gWifi.vdevPdevId, opd2515_awdl::kWmiVdevTypeAp, 0u);
        if (!vlen || !wmiSendCmd(kWmiCmdVdevCreate, gWifi.awdlCmdScratch, vlen)) {
            sm8845_usbcon_printf("[awdl] WMI VDEV 1 (AP/RAW) create failed\r\n");
            return false;
        }
        gWifi.awdlVdevCreated = true;
        memcpy(gWifi.awdlVdevMac, gWifi.awdlMac, 6u);
        IOSleep(15);
        wmiDrainEvents(8u, false);
        // Set RAW encap/decap on vdev 1 (0=RAW) so vdev 1 is isolated from vdev 0 Ethernet!
        (void)wmiSetVdevParam(kVdevParamTxEncapType, 0u, 1u);
        (void)wmiSetVdevParam(kVdevParamRxDecapType, 0u, 1u);
        (void)wmiSetVdevParam(kVdevParamDropUnencry, 0u, 1u);
        gWifi.awdlNoCabq.created();
        sm8845_usbcon_printf("[awdl] WMI VDEV 1 (AP/RAW, type=1) created mac=%02x:%02x:%02x:%02x:%02x:%02x\r\n",
                             gWifi.awdlMac[0], gWifi.awdlMac[1], gWifi.awdlMac[2],
                             gWifi.awdlMac[3], gWifi.awdlMac[4], gWifi.awdlMac[5]);
    }

    // 1b. Create mandatory self/BSS peer (peer_type=1) on vdev 1 BEFORE VDEV_START!
    // Verified in wpss_seg06.elf @ 0xc03ecfa0..0xc03ed580 & 0xc0388c78:
    //   VDEV_START rejects opmode=2 (IBSS) with status=8 if vdev->bss_peer (vdev+0xc) is NULL.
    if (!gWifi.awdlBssPeerCreated) {
        gWifi.gotAwdlPeerCreateConf = false;
        gWifi.awdlPeerCreateStatus = 0xffu;
        uint8_t pbuf[0x2cu];
        buildWmiPeerCreateCmd(pbuf, 1u, gWifi.awdlMac, 1u);
        if (!wmiSendCmd(kWmiCmdPeerCreate, pbuf, sizeof(pbuf))) {
            sm8845_usbcon_printf("[awdl] WMI VDEV 1 BSS PEER_CREATE send failed\r\n");
            return false;
        }
        for (uint32_t ms = 0; ms < 400u && !gWifi.gotAwdlPeerCreateConf; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (!gWifi.gotAwdlPeerCreateConf || gWifi.awdlPeerCreateStatus != 0u) {
            sm8845_usbcon_printf("[awdl] WMI VDEV 1 BSS PEER_CREATE fail (got=%u st=%u)\r\n",
                                 gWifi.gotAwdlPeerCreateConf ? 1u : 0u, gWifi.awdlPeerCreateStatus);
            return false;
        }
        gWifi.awdlBssPeerCreated = true;
        sm8845_usbcon_printf("[awdl] WMI VDEV 1 BSS peer created (status=0)\r\n");
    }

    // 2. Start or Restart vdev 1 on target social channel (prefer 5 GHz VHT80 per stock seq 736, fallback HT20)
    uint32_t cfreq1 = wifiAwdlCenterMhz(freqMhz);
    bool tryVht80 = (cfreq1 != 0u);
    uint32_t pmode = tryVht80 ? kWmiPhyMode11acVht80 : ((freqMhz >= 5000u) ? 4u : 5u);
    bool startOk = false;
    for (uint32_t attempt = 0; attempt < 2u; ++attempt) {
        gWifi.gotAwdlVdevStartResp = false;
        gWifi.awdlVdevStartStatus = 0xffu;
        if (!gWifi.awdlVdevStarted) {
            uint32_t slen = buildWmiVdevStartCmd(gWifi.awdlCmdScratch, 1u, freqMhz, pmode, nullptr, 0u, 100u, 0u,
                                                 tryVht80 ? cfreq1 : 0u);
            if (!slen || !wmiSendCmd(kWmiCmdVdevStart, gWifi.awdlCmdScratch, slen)) break;
        } else {
            uint32_t rlen = buildWmiVdevRestartCmd(gWifi.awdlCmdScratch, 1u, freqMhz, pmode, nullptr, 0u, 100u, 0u,
                                                   tryVht80 ? cfreq1 : 0u);
            if (!rlen || !wmiSendCmd(kWmiCmdVdevRestart, gWifi.awdlCmdScratch, rlen)) break;
        }
        for (uint32_t ms = 0; ms < 500u && !gWifi.gotAwdlVdevStartResp; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (gWifi.gotAwdlVdevStartResp && gWifi.awdlVdevStartStatus == 0u) {
            startOk = true;
            break;
        }
        if (!tryVht80) break;
        sm8845_usbcon_printf("[awdl] VDEV 1 VHT80(%u/%u) st=%u -> fallback HT20\r\n",
                             freqMhz, cfreq1, gWifi.awdlVdevStartStatus);
        tryVht80 = false;
        pmode = (freqMhz >= 5000u) ? 4u : 5u;
    }
    if (!startOk) {
        sm8845_usbcon_printf("[awdl] WMI VDEV 1 START_RESP fail (got=%u st=%u)\r\n",
                             gWifi.gotAwdlVdevStartResp ? 1u : 0u, gWifi.awdlVdevStartStatus);
        return false;
    }
    gWifi.awdlVht80 = tryVht80;
    gWifi.awdlVdevStarted = true;
    gWifi.awdlVdevMhz = freqMhz;
    gWifi.awdlPark.reset();

    // 3. Bring vdev 1 UP with fixed Apple AWDL BSSID (00:25:00:ff:94:73) — NO Beacon template sent!
    uint8_t ubuf[0x28u];
    buildWmiVdevUpCmd(ubuf, 1u, 0u, opd2515_awdl::kAwdlBssid);
    if (!wmiSendCmd(kWmiCmdVdevUp, ubuf, sizeof(ubuf))) {
        sm8845_usbcon_printf("[awdl] WMI VDEV 1 UP failed\r\n");
        return false;
    }
    wifiAwdlHoldRing(false);
    gWifi.awdlVdevUp = true;
    IOSleep(10);
    wmiDrainEvents(8u, false);
    gWifi.awdlNoCabq.restarted();
    wifiAwdlTellCabq();

    // 4. Calibrate QTimer<->TSF on vdev 1 (0x5012 action=4 -> 0x5005)
    wifiAwdlRequestTsf(1u);
    IOSleep(20);
    wmiDrainEvents(8u, false);
    if (!gWifi.awdl.clock.calibrated && gWifi.vdevUp) {
        wifiAwdlRequestTsf(0u);
        IOSleep(20);
        wmiDrainEvents(8u, false);
    }

    uint64_t nowMs = wifiNowMs();
    gWifi.awdlLastPsfTxMs = nowMs;
    gWifi.awdlLastMifTxMs = nowMs;
    gWifi.awdlLastTsfCalMs = nowMs;
    gWifi.awdlLastExpireMs = nowMs;
    gWifi.awdlMgmt.refused = 0u;
    gWifi.awdlStartCount++;
    gWifi.awdlEnabled = true;
    gWifi.awdlRestarts.failed = false;

    // 5. Transmit initial PSF immediately
    (void)wifiAwdlSendAction(opd2515_awdl::kAwdlSubtypePsf);
    sm8845_usbcon_printf("[awdl] STARTED vdev=1(AP/RAW) freq=%u MHz (ch %u, bw=%u) cc=%c%c tsfCal=%u txPsf=%u\r\n",
                         gWifi.awdlFreqMhz, opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz),
                         gWifi.awdlVht80 ? 80u : 20u,
                         cc[0], cc[1], gWifi.awdl.clock.calibrated ? 1u : 0u, gWifi.awdl.txPsfTotal);
    return true;
}

__attribute__((noinline))
bool wifiAwdlRestartVdev() {
    if (!gWifi.awdlEnabled || !gWifi.awdlVdevCreated) return false;
    uint32_t freqMhz = wifiAwdlTargetMhz();
    // Unicast frames for the ring wait in awdlDefer until this function is done. Those of AwdlUniQueue only leave it on this
    // thread, so it goes on taking frames until VDEV_DOWN.
    wifiAwdlHoldRing(true);
    wifiDeleteAllAwdlHwPeers();
    // Stock order: VDEV_STOP (wait 0x5002) -> VDEV_DOWN
    if (gWifi.awdlVdevStarted) {
        gWifi.gotAwdlVdevStopped = false;
        uint8_t sbuf[0x0cu];
        buildWmiVdevStopCmd(sbuf, 1u);
        (void)wmiSendCmd(kWmiCmdVdevStop, sbuf, sizeof(sbuf));
        for (uint32_t ms = 0; ms < 250u && !gWifi.gotAwdlVdevStopped; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (!gWifi.gotAwdlVdevStopped) gWifi.awdlVdevStopTimeouts++;
        gWifi.awdlVdevStarted = false;
    }
    if (gWifi.awdlVdevUp) {
        uint8_t dbuf[8];
        buildWmiVdevDownCmd(dbuf, 1u);
        (void)wmiSendCmd(kWmiCmdVdevDown, dbuf, sizeof(dbuf));
        gWifi.awdlVdevUp = false;
    }
    gWifi.awdlAddba.forgetAll();
    memset(gWifi.awdlOffSlotBusy, 0, sizeof(gWifi.awdlOffSlotBusy));
    wifiAwdlUniRestarted();
    const bool parked = gWifi.awdlPark.parked && freqMhz == gWifi.connFreqMhz;
    uint32_t cfreq1 = parked ? wifiAwdlParkCenterMhz() : gWifi.awdlVht80 ? wifiAwdlCenterMhz(freqMhz) : 0u;
    if (parked) gWifi.awdlParkBwMhz = cfreq1 != 0u ? 80u : 20u;
    else gWifi.awdlVht80 = cfreq1 != 0u;
    uint32_t pmode = (cfreq1 != 0u) ? kWmiPhyMode11acVht80 : ((freqMhz >= 5000u) ? 4u : 5u);
    gWifi.gotAwdlVdevStartResp = false;
    gWifi.awdlVdevStartStatus = 0xffu;
    uint32_t slen = buildWmiVdevStartCmd(gWifi.awdlCmdScratch, 1u, freqMhz, pmode, nullptr, 0u, 100u, 0u, cfreq1);
    if (!slen || !wmiSendCmd(kWmiCmdVdevStart, gWifi.awdlCmdScratch, slen)) return false;
    for (uint32_t ms = 0; ms < 400u && !gWifi.gotAwdlVdevStartResp; ms += 5u) {
        wmiDrainEvents(8u, false);
        IOSleep(5);
    }
    if (!gWifi.gotAwdlVdevStartResp || gWifi.awdlVdevStartStatus != 0u) return false;
    gWifi.awdlVdevStarted = true;
    gWifi.awdlVdevMhz = freqMhz;
    uint8_t ubuf[0x28u];
    buildWmiVdevUpCmd(ubuf, 1u, 0u, opd2515_awdl::kAwdlBssid);
    if (!wmiSendCmd(kWmiCmdVdevUp, ubuf, sizeof(ubuf))) return false;
    gWifi.awdlVdevUp = true;
    IOSleep(10);
    wmiDrainEvents(8u, false);
    gWifi.awdlNoCabq.restarted();
    wifiAwdlTellCabq();
    // Directly recreate HW peers for all active AWDL peers so none are orphaned after vdev bounce
    for (uint32_t i = 0; i < opd2515_awdl::kAwdlMaxPeers; ++i) {
        if (gWifi.awdl.peers[i].inUse) {
            uint8_t mac[6];
            memcpy(mac, gWifi.awdl.peers[i].mac, 6u);
            wifiEnsureAwdlHwPeerWorker(mac);
        }
    }
    wifiAwdlHoldRing(false);
    gWifi.awdlMgmt.refused = 0u;
    gWifi.awdlRecoverCount++;
    wifiAwdlRequestTsf(1u); // the restart can move the TSF, and every phase is kept in it
    return true;
}

bool wifiAwdlRecoverVdev() {
    const bool ok = wifiAwdlRestartVdev();
    if (!ok && gWifi.lock) { // the next try can be a long time away
        IOLockLock(gWifi.lock);
        gWifi.awdlDefer.clear();
        IOLockUnlock(gWifi.lock);
    }
    gWifi.awdlRestarts.done(ok, gWifi.awdlMgmt.ok, wifiNowMs());
    return ok;
}

// Worker thread: brings the interface up after a restart that failed. wifiAwdlDoStart() goes on from the state it finds.
__attribute__((noinline))
void wifiAwdlRetryRestart() {
    const bool ok = wifiAwdlDoStart(gWifi.awdlFreqMhz);
    gWifi.awdlRestarts.done(ok, gWifi.awdlMgmt.ok, wifiNowMs());
    // A vdev whose deletion for a new address was not confirmed is not deleted a second time.
    if (!ok && gWifi.awdlVdevCreated && memcmp(gWifi.awdlVdevMac, gWifi.awdlMac, 6u) != 0) gWifi.awdlRestarts.failed = false;
    if (gWifi.awdlRestarts.failures <= 32u) {
        sm8845_usbcon_printf("[awdl] vdev1 is down, start again -> ok=%u, next try in %u ms\r\n", ok ? 1u : 0u,
                             gWifi.awdlRestarts.failed ? gWifi.awdlRestarts.retryMs : 0u);
    }
}

__attribute__((noinline))
void wifiAwdlDoStop() {
    gWifi.awdlEnabled = false;
    gWifi.awdlRestarts.failed = false;
    gWifi.awdlPark.reset();
    gWifi.awdlVdevMhz = 0u;
    __atomic_store_n(&gWifi.awdlVisitSid, 0u, __ATOMIC_RELEASE);
    gWifi.awdlHeard = 0u;
    if (gWifi.lock) {
        // Nothing that waits now goes out after the next start, which can be a system sleep later. Whoever adds something checks
        // awdlEnabled with the lock held, so nothing is added while the rest of this function runs.
        IOLockLock(gWifi.lock);
        for (auto &t : gWifi.pendAwdlActTx) t.used = false;
        for (auto &r : gWifi.pendAwdlPeerReq) r.used = false;
        gWifi.awdlDefer.clear();
        gWifi.awdlOffTxHead = 0u;
        gWifi.awdlOffTxTail = 0u;
        gWifi.awdlOffTxCount = 0u;
        IOLockUnlock(gWifi.lock);
    }
    memset(gWifi.awdlOffSlotBusy, 0, sizeof(gWifi.awdlOffSlotBusy));
    wifiAwdlUniClear(false);
    wifiAwdlHoldRing(true);
    wifiDeleteAllAwdlHwPeers();
    // Stock order: VDEV_STOP (wait 0x5002) -> VDEV_DOWN
    if (gWifi.awdlVdevStarted) {
        gWifi.gotAwdlVdevStopped = false;
        uint8_t sbuf[0x0cu];
        buildWmiVdevStopCmd(sbuf, 1u);
        (void)wmiSendCmd(kWmiCmdVdevStop, sbuf, sizeof(sbuf));
        for (uint32_t ms = 0; ms < 400u && !gWifi.gotAwdlVdevStopped; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (!gWifi.gotAwdlVdevStopped) gWifi.awdlVdevStopTimeouts++;
        gWifi.awdlVdevStarted = false;
    }
    if (gWifi.awdlVdevUp) {
        uint8_t dbuf[8];
        buildWmiVdevDownCmd(dbuf, 1u);
        (void)wmiSendCmd(kWmiCmdVdevDown, dbuf, sizeof(dbuf));
        gWifi.awdlVdevUp = false;
    }
    gWifi.awdlAddba.forgetAll();
    (void)wifiAwdlDeleteVdev();
    sm8845_usbcon_printf("[awdl] STOPPED (rxPsf=%u rxMif=%u txPsf=%u compOk=%u compErr=%u)\r\n",
                         gWifi.awdl.rxPsfTotal, gWifi.awdl.rxMifTotal, gWifi.awdl.txPsfTotal,
                         gWifi.awdlMgmt.ok, gWifi.awdlMgmt.errors);
}

__attribute__((noinline))
void wifiAwdlDoRoc(uint32_t freqMhz, uint32_t dwellMs) {
    if (!gWifi.vdevCreated || opd2515_awdl::freqMhzToChan(freqMhz) == 0u) {
        sm8845_usbcon_printf("[awdl] roc invalid freq=%u\r\n", freqMhz);
        return;
    }
    if (!dwellMs) dwellMs = 300u;
    uint32_t vdev = gWifi.awdlVdevCreated ? 1u : 0u;
    uint32_t sid = gWifi.scanIdSeq++;
    uint32_t len = buildWmiStartRocScanCmd(gWifi.scanCmdBuf, sizeof(gWifi.scanCmdBuf), sid, vdev, freqMhz, dwellMs);
    bool ok = len > 0u && wmiSendCmd(kWmiCmdStartScan, gWifi.scanCmdBuf, len);
    sm8845_usbcon_printf("[awdl] RoC passive dwell vdev=%u freq=%u MHz dur=%ums sid=0x%x -> %u\r\n",
                         vdev, freqMhz, dwellMs, sid, ok ? 1u : 0u);
}

// ---- Parking vdev 1 on the station's channel while AWDL is idle (see AwdlPark in Opd2515AwdlProto.h) ----

// Moves the running vdev 1 to `freqMhz` with VDEV_RESTART and VDEV_UP, as wifiAwdlDoStart() does for a new channel. Its peers,
// queues and address stay.
__attribute__((noinline))
bool wifiAwdlMoveVdev(uint32_t freqMhz) {
    if (!gWifi.awdlVdevStarted || !gWifi.awdlVdevUp || opd2515_awdl::freqMhzToChan(freqMhz) == 0u) return false;
    wifiAwdlHoldRing(true);
    // awdlVht80 is the width on the AWDL channel, which peers and rates go by; the parked width does not change it.
    const bool toSta = freqMhz == gWifi.connFreqMhz && freqMhz != gWifi.awdlFreqMhz;
    const uint32_t cfreq1 = toSta ? wifiAwdlParkCenterMhz() : wifiAwdlCenterMhz(freqMhz);
    bool vht80 = cfreq1 != 0u;
    bool ok = false;
    for (uint32_t attempt = 0; attempt < 2u; ++attempt) {
        const uint32_t pmode = vht80 ? kWmiPhyMode11acVht80 : ((freqMhz >= 5000u) ? 4u : 5u);
        gWifi.gotAwdlVdevStartResp = false;
        gWifi.awdlVdevStartStatus = 0xffu;
        const uint32_t len = buildWmiVdevRestartCmd(gWifi.awdlCmdScratch, 1u, freqMhz, pmode, nullptr, 0u, 100u, 0u,
                                                    vht80 ? cfreq1 : 0u);
        if (!len || !wmiSendCmd(kWmiCmdVdevRestart, gWifi.awdlCmdScratch, len)) break;
        for (uint32_t ms = 0; ms < 500u && !gWifi.gotAwdlVdevStartResp; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        ok = gWifi.gotAwdlVdevStartResp && gWifi.awdlVdevStartStatus == 0u;
        if (ok || !vht80) break;
        vht80 = false; // the second try is at 20 MHz
    }
    if (ok) {
        if (toSta) gWifi.awdlParkBwMhz = vht80 ? 80u : 20u;
        else gWifi.awdlVht80 = vht80;
        uint8_t ubuf[0x28u];
        buildWmiVdevUpCmd(ubuf, 1u, 0u, opd2515_awdl::kAwdlBssid);
        ok = wmiSendCmd(kWmiCmdVdevUp, ubuf, sizeof(ubuf));
    }
    if (ok) {
        gWifi.awdlVdevMhz = freqMhz;
        wmiDrainEvents(8u, false);
        gWifi.awdlNoCabq.restarted();
        wifiAwdlTellCabq();
        wifiAwdlRequestTsf(1u); // the restart can move the TSF, and every phase is kept in it
    }
    wifiAwdlHoldRing(false);
    return ok;
}

// Chooses the slots to visit and the sequence PSF and MIF announce. Worker thread.
__attribute__((noinline))
void wifiAwdlParkChoose() {
    const uint8_t awdlCh = opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz);
    const uint8_t staCh = opd2515_awdl::freqMhzToChan(gWifi.connFreqMhz);
    uint8_t want[16] = {};
    uint16_t mask = 0u;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        memcpy(want, gWifi.awdlWantSeq, sizeof(want));
        IOLockUnlock(gWifi.lock);
    }
    {
        AwdlStateGuard guard;
        const uint8_t *masterSeq = nullptr;
        if (!gWifi.awdl.isMaster) {
            const opd2515_awdl::AwdlPeerEntry *m = gWifi.awdl.findPeer(gWifi.awdl.topMaster);
            if (!m || !m->hasChanSeq) m = gWifi.awdl.findPeer(gWifi.awdl.syncAddr);
            if (m && m->hasChanSeq) masterSeq = m->chanSeq;
        }
        mask = opd2515_awdl::awdlParkVisitMask(want, masterSeq, gWifi.awdl.peers, opd2515_awdl::kAwdlMaxPeers, awdlCh, staCh,
                                               gWifi.awdlParkMaxVisits);
    }
    gWifi.awdlVisit.mask = mask;
    opd2515_awdl::awdlParkAdvert(mask, want, awdlCh, staCh, gWifi.awdlParkAdvert);
}

// Starts a passive remain-on-channel scan of the AWDL channel on vdev 1. Its events go to the handler of kWmiEvtScan.
__attribute__((noinline))
void wifiAwdlParkVisit(uint32_t dwellMs, uint64_t nowMs) {
    uint32_t sid = gWifi.scanIdSeq++;
    if (sid == 0u) sid = gWifi.scanIdSeq++;
    const uint32_t len = buildWmiStartRocScanCmd(gWifi.scanCmdBuf, sizeof(gWifi.scanCmdBuf), sid, 1u, gWifi.awdlFreqMhz, dwellMs);
    __atomic_store_n(&gWifi.awdlVisitOnChan, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.awdlVisitSid, sid, __ATOMIC_RELEASE); // before the command: its events can come at once
    gWifi.awdlVisitSent = false;
    gWifi.awdlVisitStartMs = nowMs;
    gWifi.awdlVisitEndMs = nowMs + dwellMs + 600u; // the scan's own limit is the dwell + 500 ms
    if (!len || !wmiSendCmd(kWmiCmdStartScan, gWifi.scanCmdBuf, len)) {
        __atomic_store_n(&gWifi.awdlVisitSid, 0u, __ATOMIC_RELEASE);
        gWifi.awdlVisitFails++;
        return;
    }
    gWifi.awdlVisits++;
}

// The tablet's slots are counted in the master's phase. Without it and without the phase of the device the tablet synchronises
// through (after a TSF jump, or before any of their frames was heard) no slot can be aimed at, so short visits look for them:
// 160 ms, about 2.5 slots, one sequence (1049 ms) and two slots apart, so that each starts two slots later in the sequence than
// the one before and eight of them cover all 16 slots. en0 is away for at most 160 ms each time.
constexpr uint32_t kAwdlSearchMs = 160u, kAwdlSearchEveryMs = 1180u;

// Worker thread, while parked: the visits and the PSF and MIF sent during them.
__attribute__((noinline))
void wifiAwdlParkTick(uint64_t nowMs) {
    auto &v = gWifi.awdlVisit;
    if (gWifi.awdlParkMaskMs == 0u || nowMs >= gWifi.awdlParkMaskMs + 500u) {
        gWifi.awdlParkMaskMs = nowMs ? nowMs : 1u;
        wifiAwdlParkChoose();
    }
    if (__atomic_load_n(&gWifi.awdlVisitSid, __ATOMIC_ACQUIRE) != 0u) {
        const bool onChan = __atomic_exchange_n(&gWifi.awdlVisitOnChan, false, __ATOMIC_ACQ_REL);
        // Without the firmware's report the frames go at the time the visit should have reached the channel.
        const bool late = nowMs >= gWifi.awdlVisitStartMs + v.leadUs / 1000u + 15u;
        if (!gWifi.awdlVisitSent && (onChan || late)) {
            gWifi.awdlVisitSent = true;
            if (!onChan) gWifi.awdlVisitBlindTx++;
            gWifi.awdlLastPsfTxMs = nowMs;
            (void)wifiAwdlSendAction(opd2515_awdl::kAwdlSubtypePsf);
            gWifi.awdlHeard = 0u;
            gWifi.awdlLastMifTxMs = nowMs;
            (void)wifiAwdlSendAction(opd2515_awdl::kAwdlSubtypeMif);
        }
        if (nowMs >= gWifi.awdlVisitEndMs) {
            gWifi.awdlVisitLost++;
            __atomic_store_n(&gWifi.awdlVisitSid, 0u, __ATOMIC_RELEASE);
        }
        return;
    }
    if (!gWifi.awdl.clock.calibrated) return;
    uint16_t slotSeq = 0u;
    uint32_t leftUs = 0u;
    bool phase = false;
    {
        AwdlStateGuard guard;
        uint64_t cntvct = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        phase = gWifi.awdl.syncSlotClock(gWifi.awdl.clock.nowTsfUs(cntvct), &slotSeq, &leftUs);
    }
    if (!phase) {
        if (gWifi.awdlLastSearchMs == 0u || nowMs >= gWifi.awdlLastSearchMs + kAwdlSearchEveryMs) {
            gWifi.awdlLastSearchMs = nowMs;
            gWifi.awdlVisitSearches++;
            wifiAwdlParkVisit(kAwdlSearchMs, nowMs);
        }
        return;
    }
    const uint32_t dwellMs = v.plan(slotSeq, leftUs);
    if (dwellMs != 0u) wifiAwdlParkVisit(dwellMs, nowMs);
}

static void wifiAwdlDumpMgmt() {
    sm8845_usbcon_printf("[awdl] mgmt: discard=%u inspect=%u noAck=%u other=%u refused=%u\r\n",
                         gWifi.awdlMgmt.discard, gWifi.awdlMgmt.inspect, gWifi.awdlMgmt.noAck, gWifi.awdlMgmt.other,
                         gWifi.awdlMgmt.refused);
}

// Worker thread: parks vdev 1 or brings it back as AwdlPark decides. A visit in flight ends first.
__attribute__((noinline))
void wifiAwdlParkStep(uint64_t nowMs) {
    auto &pk = gWifi.awdlPark;
    opd2515_awdl::AwdlPark::In in;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        memcpy(in.want, gWifi.awdlWantSeq, sizeof(in.want));
        in.haveWant = gWifi.awdlWantSeqSet;
        for (const auto &t : gWifi.pendAwdlActTx) in.action = in.action || t.used;
        IOLockUnlock(gWifi.lock);
    }
    in.awdlCh = opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz);
    in.staCh = gWifi.staState == OPD_STA_UP ? opd2515_awdl::freqMhzToChan(gWifi.connFreqMhz) : 0u;
    in.staKey = (static_cast<uint64_t>(gWifi.activeConnGen) << 32) | gWifi.connFreqMhz;
    in.traffic = __atomic_load_n(&gWifi.awdlTrafficActive, __ATOMIC_ACQUIRE) != 0u;
    in.refused = pk.parked && gWifi.awdlMgmt.refused >= opd2515_awdl::AwdlRestarts::kErrors;
    in.lastDataMs = gWifi.awdlLastDataMs;
    in.nowMs = nowMs;
    {
        AwdlStateGuard guard;
        in.peerBusy = opd2515_awdl::awdlPeerBusy(gWifi.awdl.peers, opd2515_awdl::kAwdlMaxPeers, in.awdlCh, in.staCh,
                                                 opd2515_awdl::AwdlPark::kIdleSlots, nowMs, opd2515_awdl::AwdlPark::kPeerMs);
    }
    const bool want = pk.want(in);
    const bool follow = want && pk.parked && gWifi.awdlVdevMhz != gWifi.connFreqMhz; // the station changed its channel
    if ((want == pk.parked && !follow) || __atomic_load_n(&gWifi.awdlVisitSid, __ATOMIC_ACQUIRE) != 0u) return;
    const uint32_t to = want ? gWifi.connFreqMhz : gWifi.awdlFreqMhz;
    if (in.refused) wifiAwdlDumpMgmt();
    const bool ok = wifiAwdlMoveVdev(to);
    pk.moved(want, ok, wifiNowMs());
    // Refused frames of one channel say nothing about the other; without this the restart watchdog would act on the old count.
    gWifi.awdlMgmt.refused = 0u;
    if (ok && want) gWifi.awdlParkQuotaMark = gWifi.awdlQuotaEvts;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        gWifi.awdlUni.away.forget(); // the firmware's turns, if any, start anew
        IOLockUnlock(gWifi.lock);
    }
    gWifi.awdlVisit.have = false;
    gWifi.awdlParkMaskMs = 0u;
    gWifi.awdlLastSearchMs = 0u;
    if (ok && want) wifiAwdlParkChoose();
    sm8845_usbcon_printf("[awdl] park: vdev 1 -> %u MHz %s ok=%u why=%u (parks=%u unparks=%u fails=%u)\r\n", to,
                         want ? "parked" : "on the AWDL channel", ok ? 1u : 0u, pk.why, pk.parks, pk.unparks, pk.fails);
    if (!ok) {
        const bool rec = wifiAwdlRecoverVdev(); // on the AWDL channel: moved() cleared `parked`
        sm8845_usbcon_printf("[awdl] park: move failed, restart vdev 1 -> ok=%u\r\n", rec ? 1u : 0u);
    }
}

__attribute__((noinline))
void wifiAwdlDumpPark() {
    static constexpr const char *kPolicy[] = { "off", "auto", "force" };
    static constexpr const char *kWhy[] = { "-", "off", "station", "slots", "traffic", "frames", "data", "peer", "dfs", "refused",
                                            "gave up" };
    static_assert(sizeof(kWhy) / sizeof(kWhy[0]) == opd2515_awdl::AwdlPark::kWhyCount, "one name for each reason");
    const auto &pk = gWifi.awdlPark;
    const auto &v = gWifi.awdlVisit;
    const uint8_t *a = gWifi.awdlParkAdvert;
    using P = opd2515_awdl::AwdlPark;
    const auto &q = gWifi.awdlQuotaEvt;
    sm8845_usbcon_printf("[awdl] park: policy=%s parked=%u vdev1=%u MHz/%u why=%s set sequence=%u parks=%u unparks=%u fails=%u "
                         "strikes=%u ended(slots=%u traffic=%u frames=%u data=%u peer=%u refused=%u station=%u) "
                         "quota since park=%u last type=%u %u:%u%% %u:%u%%\r\n",
                         kPolicy[pk.policy < 3u ? pk.policy : 0u], pk.parked ? 1u : 0u, gWifi.awdlVdevMhz,
                         pk.parked ? gWifi.awdlParkBwMhz : (gWifi.awdlVht80 ? 80u : 20u),
                         kWhy[pk.why < P::kWhyCount ? pk.why : 0u], gWifi.awdlWantSeqSet ? 1u : 0u, pk.parks, pk.unparks,
                         pk.fails, pk.strikes,
                         pk.ended[P::kWhySlots], pk.ended[P::kWhyTraffic], pk.ended[P::kWhyAction], pk.ended[P::kWhyData],
                         pk.ended[P::kWhyPeer], pk.ended[P::kWhyRefused], pk.ended[P::kWhyStation],
                         gWifi.awdlQuotaEvts - gWifi.awdlParkQuotaMark, q.type, q.mhz[0], q.percent[0], q.mhz[1], q.percent[1]);
    sm8845_usbcon_printf("[awdl] park visits: mask=0x%04x max=%u dwell=%u ms lead=%u us | started=%u failed=%u lost=%u onChan=%u "
                         "blindTx=%u searches=%u | announce %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\r\n",
                         v.mask, gWifi.awdlParkMaxVisits, v.dwellMs, v.leadUs, gWifi.awdlVisits, gWifi.awdlVisitFails,
                         gWifi.awdlVisitLost, gWifi.awdlVisitOnChanEvts, gWifi.awdlVisitBlindTx, gWifi.awdlVisitSearches,
                         a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
}

__attribute__((noinline))
void wifiAwdlDumpCounts8(const char *name, const uint32_t c[8]) {
    sm8845_usbcon_printf("[awdl] x-chan %s %u %u %u %u %u %u %u %u\r\n", name, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
}

__attribute__((noinline))
void wifiAwdlDumpCounts16(const char *name, const uint32_t c[16]) {
    sm8845_usbcon_printf("[awdl] x-chan %s %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\r\n", name, c[0], c[1], c[2], c[3], c[4],
                         c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15]);
}

// How WMI_OFFCHAN_DATA_TX sends first tries; see AwdlFastTx.
__attribute__((noinline))
void wifiAwdlDumpFast() {
    const uint32_t rate = gWifi.awdlUniRate;
    const auto &t = gWifi.awdlUni.tune;
    const auto &f = gWifi.awdlUni.fastTx;
    const uint32_t format = offchanRateFormat(rate);
    if (format == kOffchanOfdm) {
        sm8845_usbcon_printf("[awdl] offchan tx: ofdm %u Mbit/s", offchanRateMbps(rate));
    } else {
        sm8845_usbcon_printf("[awdl] offchan tx: %s mcs %u nss %u bw %u (%u Mbit/s)%s", format == kOffchanHt ? "ht" : "vht", rate & 0xffu,
                             (rate >> 10) & 3u, 20u << ((rate >> 12) & 3u), offchanRateMbps(rate), gWifi.awdlVht80 ? "" : " as bw 20");
    }
    sm8845_usbcon_printf(" type=%u offamsdu=%u offlen=%u offself=%u auto=%u fast=%u\r\n", (rate & kOffchanTypeData) ? 1u : 0u, t.offAmsdu, t.offLen,
                         t.offSelf, gWifi.awdlTxAuto ? 1u : 0u, t.fast);
    sm8845_usbcon_printf("[awdl] fast tx: stopped=%u sent=%u ok=%u fail=%u noReport=%u row=%u joined(2=%u 3=%u 4=%u 5=%u) noCaps=%u\r\n",
                         f.stop, f.sent, f.ok, f.fail, f.noReport, f.row, f.joined[2], f.joined[3], f.joined[4], f.joined[5], f.noCaps);
    sm8845_usbcon_printf("[awdl] fast tx: %u in the air, %u us each\r\n", gWifi.awdlUni.fastInFlight, gWifi.awdlUni.fastFrameUs);
    if (!gWifi.awdlTxAuto) return;
    // The level of each device that gets full frames that way; see AwdlAutoRate.
    for (const auto &flow : gWifi.awdlUni.flows) {
        const auto &a = flow.fit;
        if (a.tries == 0u && a.ups == 0u && a.downs == 0u) continue;
        sm8845_usbcon_printf("[awdl] auto rate %02x:%02x:%02x:%02x:%02x:%02x level=%u of %u up=%u down=%u now(%u of %u failed) wait=%u ms\r\n",
                             flow.dst[0], flow.dst[1], flow.dst[2], flow.dst[3], flow.dst[4], flow.dst[5], a.level,
                             opd2515_awdl::AwdlAutoRate::kTop, a.ups, a.downs, a.fails, a.tries, a.waitMs);
    }
}

__attribute__((noinline))
void wifiAwdlDumpRow(const char *name, const uint32_t *v, uint32_t n) {
    sm8845_usbcon_printf("[awdl] rx %s", name);
    for (uint32_t i = 0u; i < n; ++i) sm8845_usbcon_printf(" %u", v[i]);
    sm8845_usbcon_printf("\r\n");
}

// The same counts for both interfaces, one below the other; see RxFormatMeter.
__attribute__((noinline))
void wifiAwdlDumpRxFormat() {
    for (uint32_t k = 0u; k < 2u; ++k) {
        const RxFormatMeter &m = k == 0u ? gWifi.awdlRxFormat : gWifi.en0RxFormat;
        sm8845_usbcon_printf("[awdl] rx by descriptor, %s: frames=%u ampdu=%u bw(20=%u 40=%u 80=%u 160=%u) nss(1=%u 2=%u other=%u)\r\n",
                             k == 0u ? "awdl0" : "en0", m.frames, m.ampdu, m.bw[0], m.bw[1], m.bw[2], m.bw[3], m.nss[1], m.nss[2], m.nss[0]);
        wifiAwdlDumpRow("  tid          :", m.tid, 16u);
        wifiAwdlDumpRow("  tid in ampdu :", m.tidAmpdu, 16u);
        wifiAwdlDumpRow("  11a,b,n,ac,ax,-,be,-:", m.phy, 8u);
        wifiAwdlDumpRow("  mcs          :", m.mcs, 16u);
    }
}

// How the other devices send to us; see AwdlRxMeter.
__attribute__((noinline))
void wifiAwdlDumpRx() {
    const auto &m = gWifi.awdlRxMeter;
    const auto &a = gWifi.awdlAddba;
    sm8845_usbcon_printf("[awdl] rx: frames=%u group=%u retry=%u pm=%u dup=%u old=%u gaps=%u missing=%u ampdu=%u of %u retryDiffers=%u tidDiffers=%u noSlot=%u hwDup=%u err=%u\r\n",
                         m.frames, m.group, m.retry, m.pm, m.dup, m.old, m.gaps, m.missing, m.ampdu, m.described, m.retryDiffers,
                         m.tidDiffers, m.noSlot, gWifi.dpRxReoDupDrop, static_cast<uint32_t>(gWifi.dpRxErr));
    uint32_t requests = 0u;
    for (uint32_t n : gWifi.awdlAddbaTid) requests += n;
    sm8845_usbcon_printf("[awdl] rx addba: requests=%u acked=%u resent=%u given up=%u (en0 and awdl0: %u)\r\n", requests, a.acked, a.resent, a.given,
                         gWifi.rxAddbaReqCount);
    wifiAwdlDumpRow("addba by tid      :", gWifi.awdlAddbaTid, 16u);
    wifiAwdlDumpRow("gap <1,2,4,8,16,32,64,more ms:", m.gap, opd2515_awdl::AwdlRxMeter::kBuckets);
    wifiAwdlDumpRow("tid in header,none:", m.headTid, 17u);
    wifiAwdlDumpRow("  of those ampdu  :", m.headAmpdu, 17u);
    wifiAwdlDumpRow("slot frames:", m.slotFrames, 16u);
    sm8845_usbcon_printf("[awdl] rx slot KiB   :");
    for (uint64_t b : m.slotBytes) sm8845_usbcon_printf(" %u", static_cast<uint32_t>(b / 1024u));
    sm8845_usbcon_printf("\r\n");
    wifiAwdlDumpRxFormat();
}

// Worker thread: the last MIF of the device with this number in `awdl peers`, byte for byte.
__attribute__((noinline))
void wifiAwdlDumpMif(uint32_t i) {
    const bool there = i < opd2515_awdl::kAwdlMaxPeers && gWifi.awdl.peers[i].inUse;
    const auto *m = there ? gWifi.awdlMifs.take(i, gWifi.awdl.peers[i].mac, wifiNowMs()) : nullptr;
    if (!m) {
        sm8845_usbcon_printf("[awdl] mif %u: nothing to print (printed %u of %u, one per %u ms)\r\n", i, gWifi.awdlMifs.dumps,
                             opd2515_awdl::AwdlMifStore::kMaxDumps, opd2515_awdl::AwdlMifStore::kGapMs);
        return;
    }
    sm8845_usbcon_printf("[awdl] mif %u of %02x:%02x:%02x:%02x:%02x:%02x: %u bytes%s\r\n", i, m->mac[0], m->mac[1], m->mac[2], m->mac[3],
                         m->mac[4], m->mac[5], m->len, m->len > opd2515_awdl::AwdlMifStore::kBytes ? ", cut" : "");
    opd2515_awdl::AwdlMifStore::each(*m, [](uint32_t type, uint32_t len, uint32_t at, const uint8_t *b, uint32_t n) {
        sm8845_usbcon_printf("[awdl] tlv 0x%02x len=%u +%u:", type, len, at);
        for (uint32_t k = 0u; k < n; ++k) sm8845_usbcon_printf(" %02x", b[k]);
        sm8845_usbcon_printf("\r\n");
    });
}

// Worker thread: asks the hardware for the state of one reorder queue of the device in hardware slot `slot`.
__attribute__((noinline))
void wifiAwdlDumpReoQueue(uint32_t slot, uint32_t tid) {
    if (slot >= kAwdlHwMaxPeers || tid > 15u || gWifi.awdlHwPeers[slot].state != opd2515_awdl::kAwdlHwLive) {
        sm8845_usbcon_printf("[awdl] reoq: no device in hw[%u], or no such tid\r\n", slot);
        return;
    }
    const uint64_t q = wifiPeerReoQdescIova(1u, gWifi.awdlHwPeers[slot].mac, static_cast<uint8_t>(tid));
    gWifi.reoStatusLogQuota = 4u;
    const bool ok = wifiReoSendGetQueueStats(q);
    for (uint32_t ms = 0u; ms < 40u && gWifi.reoStatusLogQuota == 4u; ms += 2u) {
        IOSleep(2);
        dpReapReoStatus();
    }
    gWifi.reoStatusLogQuota = 0u;
    sm8845_usbcon_printf("[awdl] reoq hw[%u] tid=%u ba=0x%04x sent=%u\r\n", slot, tid, gWifi.awdlHwPeers[slot].baTids, ok ? 1u : 0u);
}

__attribute__((noinline))
void wifiAwdlDumpTune() {
    const auto &t = gWifi.awdlUni.tune;
    sm8845_usbcon_printf("[awdl] x-chan tune: flow=%u total=%u hold=%u holdmax=%u ms tail=%u head=%u TU period=%u TU slow=%u of %u\r\n",
                         t.flow, t.total, t.holdMs, t.holdMaxMs, t.tailTu, t.headTu, t.periodTu,
                         t.rateFails, opd2515_awdl::kAwdlUniRateWindow);
    sm8845_usbcon_printf("[awdl] ring tune: ring=%u ringtotal=%u lead=%u back=%u TU ringhold=%u ringoff=%u ms queue=%u amsdu=%u\r\n",
                         t.ring, t.ringTotal, t.leadTu, t.backTu, t.ringHoldMs, t.ringOffMs, t.queue, t.amsdu);
    sm8845_usbcon_printf("[awdl] tune: sametail=%u cold=%u TU busy=%u ms\r\n", t.sameTailTu, t.coldTu, t.busyMs);
    wifiAwdlDumpFast();
}

__attribute__((noinline))
void wifiAwdlDumpChannelTime() {
    const auto &e = gWifi.awdlQuotaEvt;
    sm8845_usbcon_printf("[awdl] channel time by the firmware: events=%u type=%u %u:%u%% %u:%u%%\r\n",
                         gWifi.awdlQuotaEvts, e.type, e.mhz[0], e.percent[0], e.mhz[1], e.percent[1]);
}

// Where the time of cross-channel unicast goes; see AwdlUniMeter.
__attribute__((noinline))
void wifiAwdlDumpUniMeter() {
    using namespace opd2515_awdl;
    const auto &m = gWifi.awdlUni.meter;
    const auto ms = [&](AwdlUniWait k) { return static_cast<uint32_t>(m.waitUs[k] / 1000u); };
    sm8845_usbcon_printf(
        "[awdl] x-chan held ms: away=%u margin=%u pause=%u probe=%u flow=%u total=%u room=%u scan=%u self=%u switch=%u idle=%u\r\n",
        ms(kAwdlUniAway), ms(kAwdlUniMargin), ms(kAwdlUniHeld), ms(kAwdlUniProbe), ms(kAwdlUniFlowFull),
        ms(kAwdlUniTotalFull), ms(kAwdlUniNoRoom), ms(kAwdlUniPaused), ms(kAwdlUniSelfAway), ms(kAwdlUniSwitch), ms(kAwdlUniIdle));
    wifiAwdlDumpCounts8("report ok   <2,4,8,16,32,64,128,more ms:", m.okDelay);
    wifiAwdlDumpCounts8("report fail <2,4,8,16,32,64,128,more ms:", m.failDelay);
    wifiAwdlDumpCounts8("report gap  <1,2,4,8,16,32,64,more ms:", m.gap);
    wifiAwdlDumpCounts16("slot  ok  :", m.okSlot);
    wifiAwdlDumpCounts16("slot  fail:", m.failSlot);
    wifiAwdlDumpCounts16("phase ok  :", m.okPhase);
    wifiAwdlDumpCounts16("phase fail:", m.failPhase);
    wifiAwdlDumpTune();
    wifiAwdlDumpChannelTime();
    wifiAwdlDumpRing();
}

// Worker thread: see AwdlNarrow. It does not depend on awdl0 being up, which is one of its conditions.
__attribute__((noinline))
void wifiNarrowTick() {
    opd2515_awdl::AwdlNarrow::In in;
    in.nowMs = wifiNowMs();
    in.up = gWifi.staState == OPD_STA_UP && gWifi.connFreqMhz >= 4900u;
    in.free = !gWifi.scanActive && !gWifi.linkCheck.active && __atomic_load_n(&gWifiPark, __ATOMIC_ACQUIRE) == kWifiRun;
    in.apart = gWifi.awdlEnabled && gWifi.awdlVdevUp && wifiAwdlCrossChan();
    in.joinMhz = gWifi.widthNotify ? gWifi.connBwMhz : 20u;
    in.link = gWifi.activeConnGen;
    in.frames = gWifi.awdlRxFormat.frames + gWifi.awdlUni.stats.delivered + gWifi.awdlTclCompOk;
    in.rxAll = gWifi.en0RxFormat.frames;
    in.rxWide = in.rxAll - gWifi.en0RxFormat.bw[0];
    in.quiet = gWifi.quietCount;
    auto &n = gWifi.awdlNarrow;
    const uint8_t before = n.answer;
    const uint32_t mhz = n.step(in);
    if (n.answer != before && n.answer != opd2515_awdl::AwdlNarrow::kUnknown) {
        sm8845_usbcon_printf("[wifi] en0 20 MHz: the AP %s\r\n", n.answer == opd2515_awdl::AwdlNarrow::kFollowed ? "follows" :
                             n.answer == opd2515_awdl::AwdlNarrow::kIgnored ? "still sends wider frames" : "is not heard any more");
    }
    if (mhz == 0u) return;
    const bool ok = wmiSetVdevParam(kVdevParamWidthNotify, chWidthCode(mhz));
    n.sent(mhz, ok, in);
    if (n.narrowed + n.restored + n.failed <= 64u) {
        sm8845_usbcon_printf("[wifi] en0 to %u MHz (associated with %u) sent=%u\r\n", mhz, gWifi.connBwMhz, ok ? 1u : 0u);
    }
}

__attribute__((noinline))
void wifiAwdlDumpNarrow() {
    static const char *const kModes[] = { "off", "on", "auto" };
    static const char *const kAnswers[] = { "not known", "follows", "still sends wider", "not heard" };
    const auto &n = gWifi.awdlNarrow;
    sm8845_usbcon_printf("[wifi] en0 width: told=%u joined=%u MHz narrow=%s transfer=%u AP=%s | to20=%u back=%u notSent=%u ignored=%u firmware=%u rejoin20=%u\r\n",
                         n.narrow ? 20u : gWifi.connBwMhz, gWifi.connBwMhz, kModes[n.mode], n.transfer ? 1u : 0u, n.narrow ? kAnswers[n.answer] : "-",
                         n.narrowed, n.restored, n.failed, n.ignored, gWifi.widthNotify ? 1u : 0u, gWifi.joinOnly20 ? 1u : 0u);
}

__attribute__((noinline))
void wifiAwdlDumpStatus() {
    const auto &a = gWifi.awdl;
    sm8845_usbcon_printf(
        "[awdl] en=%u vdev1(cr=%u st=%u up=%u) freq=%u(ch%u,bw=%u) mac=%02x:%02x:%02x:%02x:%02x:%02x tsfCal=%u\r\n",
        gWifi.awdlEnabled ? 1u : 0u,
        gWifi.awdlVdevCreated ? 1u : 0u, gWifi.awdlVdevStarted ? 1u : 0u, gWifi.awdlVdevUp ? 1u : 0u,
        gWifi.awdlFreqMhz, opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz), gWifi.awdlVht80 ? 80u : 20u,
        gWifi.awdlMac[0], gWifi.awdlMac[1], gWifi.awdlMac[2],
        gWifi.awdlMac[3], gWifi.awdlMac[4], gWifi.awdlMac[5],
        a.clock.calibrated ? 1u : 0u);
    wifiAwdlDumpPark();
    sm8845_usbcon_printf(
        "[awdl] elect: master=%u top=%02x:%02x:%02x:%02x:%02x:%02x(m=%u dist=%u off=%lldus) peers=%u\r\n",
        a.isMaster ? 1u : 0u,
        a.topMaster[0], a.topMaster[1], a.topMaster[2],
        a.topMaster[3], a.topMaster[4], a.topMaster[5],
        a.topMasterMetric, a.distToMaster, (long long)a.masterTsfOffsetUs, a.activePeerCount());
    sm8845_usbcon_printf(
        "[awdl] stats: rx_psf=%u rx_mif=%u tx_psf=%u tx_mif=%u tx_data=%u rx_data=%u comp=%u/%u rec=%u txmode=%u tclComp=%u/%u offComp=%u/%u/%u defer=%u/%u/%u/%u scanSkip=%u amsdu=%u pad=%u osnap=%u fcs=%u rxOtherAct=%u drop(self=%u trunc=%u evict=%u raw=%u/%u/%u/%u)\r\n",
        a.rxPsfTotal, a.rxMifTotal, a.txPsfTotal, a.txMifTotal,
        a.txDataTotal, a.rxDataTotal,
        gWifi.awdlMgmt.ok, gWifi.awdlMgmt.errors, gWifi.awdlRecoverCount,
        gWifi.awdlDataTxMode, gWifi.awdlTclCompOk, gWifi.awdlTclCompErr,
        gWifi.awdlOffCompOk, gWifi.awdlOffCompErr, gWifi.awdlOffTxDropFull,
        gWifi.awdlDeferEnq, gWifi.awdlDeferFlush, gWifi.awdlDeferTimeout, gWifi.awdlDeferDropFull,
        gWifi.awdlScanSkipped,
        a.drops.dataRxAmsdu, a.drops.dataRxQosPad, a.drops.dataRxOuterSnap, a.drops.dataRxFcsTrim,
        gWifi.awdlActionRxOther,
        a.drops.afSelfLoop, a.drops.afTruncTlv, a.drops.peerTableEvict,
        a.drops.dataRxNotData, a.drops.dataRxBadDs, a.drops.dataRxBadLlc, a.drops.dataRxBadMagic);
    wifiAwdlDumpMgmt();
    sm8845_usbcon_printf("[awdl] switches: nocabq=%u(sent %u) idlemif=%u | stopTimeout=%u offLastErr=%u txWhileDown=%u\r\n",
                         gWifi.awdlNoCabq.value(), gWifi.awdlNoCabq.told, gWifi.awdlIdleMif ? 1u : 0u, gWifi.awdlVdevStopTimeouts, gWifi.awdlOffLastErr,
                         __atomic_load_n(&gWifi.awdlTxWhileDown, __ATOMIC_RELAXED));
    const auto &u = gWifi.awdlUni;
    sm8845_usbcon_printf(
        "[awdl] unicast x-chan: queued=%u delivered=%u retry=%u drop(timeout=%u retries=%u full=%u) noReport=%u now(wait=%u air=%u overdue=%u) rate=%u slowed=%u\r\n",
        u.stats.queued, u.stats.delivered, u.stats.retries, u.stats.dropTimeout, u.stats.dropRetries, u.stats.dropFull,
        u.stats.noReport, u.count - u.inFlight - u.silent - u.mates, u.inFlight, u.silent, offchanRateMbps(gWifi.awdlUniRate), u.stats.slowed);
    wifiAwdlDumpUniMeter();
    wifiAwdlDumpDirect();
    wifiAwdlDumpRx();
    wifiAwdlDumpNarrow();
}

// Which way unicast to a device takes now and why, and what became of the frames so far.
__attribute__((noinline))
void wifiAwdlDumpPath(const uint8_t *mac) {
    const bool cross = wifiAwdlCrossChan();
    AwdlRingDev dev;
    bool queued = false;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        dev = wifiAwdlRingDev(mac);
        queued = gWifi.awdlUni.waiting(mac);
        IOLockUnlock(gWifi.lock);
    }
    const auto *q = gWifi.awdlQueuePaths.find(mac);
    const uint32_t mode = gWifi.awdlDataTxMode;
    const AwdlTxPath path = awdlSelectDataTxPath(mode, cross, false, queued, dev);
    const char *why = !cross ? "same channel" : mode != kAwdlTxModeDirect ? "txmode" : !dev.peer ? "no usable HW peer" :
                      !dev.dense ? "few or unknown slots" : "device on the channel";
    sm8845_usbcon_printf("[awdl]      path=%s (%s)%s%s", path == AwdlTxPath::kRing ? "ring" : path == AwdlTxPath::kQueue ? "queue" : "0x7009", why,
                         dev.deferred ? " waiting for the ring" : "", queued ? " waiting in the queue" : "");
    if (q) sm8845_usbcon_printf(" queue=%u", q->frames);
    if (const auto *d = gWifi.awdlPaths.find(mac)) {
        sm8845_usbcon_printf(" ring=%u ring reasons 0-6,more:", d->frames);
        for (uint32_t n : d->done) sm8845_usbcon_printf(" %u", n);
    }
    sm8845_usbcon_printf("\r\n");
}

__attribute__((noinline))
void wifiAwdlDumpPeers() {
    uint32_t cnt = gWifi.awdl.activePeerCount();
    sm8845_usbcon_printf("[awdl] === AWDL Peers: %u active ===\r\n", cnt);
    sm8845_usbcon_printf("[awdl] HW slots: evict=%u reject=%u delTimeout=%u kickout=%u\r\n",
                         gWifi.awdlHwEvicts, gWifi.awdlHwRejects, gWifi.awdlHwDelTimeouts, gWifi.awdlKickoutCount);
    for (uint32_t i = 0; i < kAwdlHwMaxPeers; ++i) {
        const auto &h = gWifi.awdlHwPeers[i];
        if (h.state == opd2515_awdl::kAwdlHwFree) continue;
        const uint64_t now = wifiNowMs();
        sm8845_usbcon_printf("[awdl]  hw[%u] %02x:%02x:%02x:%02x:%02x:%02x %s%s ba=0x%04x data=%llums ago\r\n",
                             i, h.mac[0], h.mac[1], h.mac[2], h.mac[3], h.mac[4], h.mac[5],
                             h.state == opd2515_awdl::kAwdlHwLive ? "live" : "stuck", h.kicked ? " kicked" : "", h.baTids,
                             static_cast<unsigned long long>(h.lastDataMs ? now - h.lastDataMs : 0u));
    }
    for (uint32_t i = 0; i < opd2515_awdl::kAwdlMaxPeers; ++i) {
        const auto &p = gWifi.awdl.peers[i];
        if (!p.inUse) continue;
        sm8845_usbcon_printf(
            "[awdl]  [%u] %02x:%02x:%02x:%02x:%02x:%02x rssi=%d freq=%u psf=%u mif=%u mch=%u topM=%u ver=0x%02x/%u phase=%u\r\n",
            i, p.mac[0], p.mac[1], p.mac[2], p.mac[3], p.mac[4], p.mac[5],
            p.lastRssi, p.lastFreqMhz, p.rxPsfCount, p.rxMifCount, p.masterChan,
            p.topMasterMetric, p.peerVer, p.devClass, p.hasPhase ? 1u : 0u);
        sm8845_usbcon_printf("[awdl]      seq=");
        for (uint32_t s = 0u; s < 16u; ++s) sm8845_usbcon_printf("%s%u", s ? "," : "", p.chanSeq[s]);
        sm8845_usbcon_printf(" ht=%u/0x%04x/%uss vht=%u/0x%08x/%uss\r\n", p.hasHt ? 1u : 0u, p.htCaps, p.htStreams,
                             p.hasVht ? 1u : 0u, p.vhtCaps, p.vhtStreams);
        wifiAwdlDumpPath(p.mac);
    }
}

// Worker thread: moves the waiting frames of `txmode 4` to the ring while their device is on the channel. A device without a usable
// firmware peer gets its frames through AwdlUniQueue, in the same order.
__attribute__((noinline))
void wifiAwdlFlushDirect(uint64_t nowMs) {
    using opd2515_awdl::AwdlDeferList;
    if (!gWifi.lock || !gWifi.txLock) return;
    for (uint32_t pass = 0u; pass < 128u && __atomic_load_n(&gWifi.awdlDefer.count, __ATOMIC_RELAXED) != 0u; ++pass) {
        if (wifiAwdlRingFull()) {
            IOLockLock(gWifi.txLock);
            dpReapTxCompLocked();
            IOLockUnlock(gWifi.txLock);
            if (wifiAwdlRingFull()) return;
        }
        uint64_t cntvct = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        uint32_t len = 0u;
        bool late = false, moved = false, queued = false;
        uint8_t dst[6] = {};
        IOLockLock(gWifi.lock);
        const int buf = gWifi.awdlDefer.take(nowMs, [&](const uint8_t *d) {
            return !wifiAwdlRingDev(d).usable() || (!gWifi.awdlUni.waiting(d) && wifiAwdlMayRingAt(d, cntvct));
        }, &late, AwdlDeferList::kSequenceMs);
        if (buf >= 0) {
            const auto &q = gWifi.awdlDeferQ[buf];
            len = q.len <= sizeof(gWifi.awdlTxRawBuf) ? q.len : 0u;
            memcpy(gWifi.awdlTxRawBuf, q.frame, len);
            if (len >= 10u) memcpy(dst, q.frame + 4u, 6u);
            moved = !wifiAwdlRingDev(dst).usable();
            if (moved) {
                uint8_t *raw = static_cast<uint8_t *>(IOMallocData(kAwdlRawBufBytes));
                queued = raw && gWifi.awdlUni.add(dst, raw, static_cast<uint16_t>(len), nowMs);
                if (queued) {
                    memcpy(raw, q.frame, len);
                    gWifi.awdlQueuePaths.sent(dst, nowMs);
                } else if (raw) IOFreeData(raw, kAwdlRawBufBytes);
            }
        }
        IOLockUnlock(gWifi.lock);
        if (buf < 0) return;
        if (moved) {
            if (!queued) {
                gWifi.awdlDeferDropFull++;
                continue;
            }
            gWifi.awdlDeferMoved++;
        } else if (late) {
            gWifi.awdlDeferLate++; // its device is not where its sequence says
        } else if (wifiTxAwdlRawTcl(gWifi.awdlTxRawBuf, len) == 0) {
            gWifi.awdlDeferFlush++;
        } else {
            gWifi.awdlDeferDropFull++;
            return;
        }
    }
}

// Worker thread: the TSF, firmware peers and the expiry of devices, parked or not.
__attribute__((noinline))
void wifiAwdlHousekeeping(uint64_t nowMs) {
    if (nowMs >= gWifi.awdlLastTsfCalMs && nowMs - gWifi.awdlLastTsfCalMs >= 2000u) {
        gWifi.awdlLastTsfCalMs = nowMs;
        wifiAwdlRequestTsf(1u);
    }
    if (nowMs >= gWifi.awdlLastHwScanMs && nowMs - gWifi.awdlLastHwScanMs >= 1000u) {
        gWifi.awdlLastHwScanMs = nowMs;
        const uint32_t next = opd2515_awdl::nextAwdlHwPeer(
            gWifi.awdlHwPeers, kAwdlHwMaxPeers, gWifi.awdl.peers, opd2515_awdl::kAwdlMaxPeers, nowMs);
        if (next < opd2515_awdl::kAwdlMaxPeers) {
            uint8_t mac[6];
            memcpy(mac, gWifi.awdl.peers[next].mac, 6u);
            wifiEnsureAwdlHwPeerWorker(mac);
        }
    }
    if (nowMs >= gWifi.awdlLastExpireMs && nowMs - gWifi.awdlLastExpireMs >= 5000u) {
        gWifi.awdlLastExpireMs = nowMs;
        uint32_t exp = 0u;
        {
            AwdlStateGuard guard;
            exp = gWifi.awdl.expirePeers(nowMs, opd2515_awdl::kAwdlPeerTimeoutMs, nullptr, 0u);
        }
        for (uint32_t i = 0; i < kAwdlHwMaxPeers; ++i) {
            if (opd2515_awdl::awdlHwMayDelete(gWifi.awdlHwPeers, kAwdlHwMaxPeers) &&
                opd2515_awdl::awdlHwSlotOrphan(gWifi.awdlHwPeers[i], gWifi.awdl.peers,
                                               opd2515_awdl::kAwdlMaxPeers, nowMs)) {
                (void)wifiDeleteAwdlHwPeer(i);
            }
        }
        if (exp > 0u && gWifi.awdlEvents && gWifi.awdlEvents->on_state_changed) {
            opd2515_wifi_awdl_status_get(&gWifi.awdlStatusTmp);
            gWifi.awdlEvents->on_state_changed(&gWifi.awdlStatusTmp);
            gWifi.awdlLastStateNotifyMs = nowMs;
        }
    }
}

__attribute__((noinline))
void wifiAwdlTickWorker(uint64_t nowMs) {
    // 1. Synchronous sleep quiesce has highest priority (<50 ms)
    if (__atomic_exchange_n(&gWifi.pendAwdlSleep, false, __ATOMIC_ACQ_REL)) {
        wifiAwdlDoStop();
        __atomic_fetch_add(&gWifi.awdlCmdDoneSeq, 1u, __ATOMIC_RELEASE);
        return;
    }

    // 2. Serial hot-debug op
    uint32_t op = __atomic_exchange_n(&gWifi.pendAwdlOp, WifiCtrlState::kAwdlOpNone, __ATOMIC_ACQ_REL);
    if (op != WifiCtrlState::kAwdlOpNone) {
        if (op == WifiCtrlState::kAwdlOpStart || op == WifiCtrlState::kAwdlOpChan) {
            (void)wifiAwdlDoStart(gWifi.pendAwdlArg0);
        } else if (op == WifiCtrlState::kAwdlOpStop) {
            wifiAwdlDoStop();
        } else if (op == WifiCtrlState::kAwdlOpPsf) {
            bool ok = wifiAwdlSendAction(opd2515_awdl::kAwdlSubtypePsf);
            sm8845_usbcon_printf("[awdl] manual PSF TX -> %u (tx_psf=%u)\r\n", ok ? 1u : 0u, gWifi.awdl.txPsfTotal);
        } else if (op == WifiCtrlState::kAwdlOpRoc) {
            wifiAwdlDoRoc(gWifi.pendAwdlArg0, gWifi.pendAwdlArg1);
        } else if (op == WifiCtrlState::kAwdlOpTsf) {
            wifiAwdlRequestTsf(gWifi.pendAwdlArg0);
        } else if (op == WifiCtrlState::kAwdlOpMif) {
            wifiAwdlDumpMif(gWifi.pendAwdlArg0);
        } else if (op == WifiCtrlState::kAwdlOpReoq) {
            wifiAwdlDumpReoQueue(gWifi.pendAwdlArg0, gWifi.pendAwdlArg1);
        }
        __atomic_fetch_add(&gWifi.awdlCmdDoneSeq, 1u, __ATOMIC_RELEASE);
    }

    // 3. Pending configure() from Opd2515WifiAwdl.cpp (wifip2pd)
    bool doCfg = false;
    int cfgEn = 0;
    uint32_t cfgMode = 0u;
    uint8_t cfgMac[6] = {};
    bool cfgHasMac = false;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        if (gWifi.pendAwdlCfg) {
            doCfg = true;
            cfgEn = gWifi.pendAwdlCfgEn;
            cfgMode = gWifi.pendAwdlCfgMode;
            cfgHasMac = gWifi.pendAwdlCfgHasMac;
            memcpy(cfgMac, gWifi.pendAwdlCfgMac, 6u);
            gWifi.pendAwdlCfg = false;
        }
        IOLockUnlock(gWifi.lock);
    }
    if (doCfg) {
        gWifi.awdlOperMode = cfgMode;
        bool macChanged = false;
        if (cfgHasMac && (cfgMac[0] & 1u) == 0u &&
            (cfgMac[0] | cfgMac[1] | cfgMac[2] | cfgMac[3] | cfgMac[4] | cfgMac[5]) != 0u) {
            macChanged = (memcmp(gWifi.awdlMac, cfgMac, 6u) != 0);
            memcpy(gWifi.awdlMac, cfgMac, 6u);
        }
        if (cfgEn && cfgMode != 0u) {
            if (!gWifi.awdlEnabled || !gWifi.awdlVdevUp || macChanged) {
                // The sequence given to opd2515_wifi_awdl_set_chanseq(), if any; awdl.init() does not touch it. Without one,
                // wifiAwdlDoStart() picks the channel.
                uint32_t startFreq = 0u;
                if (gWifi.lock && gWifi.awdlChanSeqCount) {
                    uint8_t seq[16];
                    IOLockLock(gWifi.lock);
                    for (uint32_t i = 0u; i < 16u; ++i) seq[i] = opd2515_awdl::freqMhzToChan(gWifi.awdlChanSeqFreqs[i]);
                    const uint8_t sta = gWifi.staState == OPD_STA_UP ? opd2515_awdl::freqMhzToChan(gWifi.connFreqMhz) : 0u;
                    startFreq = opd2515_awdl::chanToFreqMhz(opd2515_awdl::awdlStartChan(seq, sta));
                    IOLockUnlock(gWifi.lock);
                }
                (void)wifiAwdlDoStart(startFreq);
            }
        } else {
            if (gWifi.awdlEnabled || gWifi.awdlVdevUp) wifiAwdlDoStop();
        }
        if (gWifi.awdlEvents && gWifi.awdlEvents->on_state_changed) {
            opd2515_wifi_awdl_status_get(&gWifi.awdlStatusTmp);
            gWifi.awdlEvents->on_state_changed(&gWifi.awdlStatusTmp);
            gWifi.awdlLastStateNotifyMs = nowMs;
        }
    }

    // 3b. Pending MAC rotation from setHardwareAddress / IPv6 EUI-64 sync
    bool doMacRot = false;
    uint8_t rotMac[6] = {};
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        if (gWifi.pendAwdlMacChange) {
            memcpy(rotMac, gWifi.pendAwdlMac, 6u);
            gWifi.pendAwdlMacChange = false;
            doMacRot = true;
        }
        IOLockUnlock(gWifi.lock);
    }
    if (doMacRot && memcmp(gWifi.awdlMac, rotMac, 6u) != 0) {
        memcpy(gWifi.awdlMac, rotMac, 6u);
        if (gWifi.awdlEnabled && gWifi.awdlVdevUp) {
            (void)wifiAwdlDoStart(gWifi.awdlFreqMhz);
        }
    }

    wifiAwdlRingReports();
    wifiAwdlUniState();
    // Before the returns below: the deadline also holds while the interface is down, during a scan and while joining.
    wifiAwdlUniExpire();
    wifiAwdlFastTell();

    if (gWifi.awdlEnabled && !gWifi.awdlVdevUp && gWifi.awdlRestarts.retry(wifiNowMs()) && !gWifi.scanActive &&
        (gWifi.staState < OPD_STA_AUTH || gWifi.staState >= OPD_STA_UP)) {
        wifiAwdlRetryRestart();
    }

    if (!gWifi.awdlEnabled || !gWifi.awdlVdevUp) {
        return;
    }

    wifiAwdlTellCabq();

    // Refresh nowMs after any synchronous start/stop/MAC-rotation above so unsigned deltas never underflow!
    nowMs = wifiNowMs();

    // Pause AWDL TX while vdev 0 is running an off-channel background scan or actively joining (AUTH/ASSOC/KEYS)!
    if (gWifi.scanActive || (gWifi.staState >= OPD_STA_AUTH && gWifi.staState < OPD_STA_UP)) {
        wifiAwdlUniPaused();
        return;
    }

    // The station joined a different channel of the block an 80 MHz AWDL interface is on.
    if (gWifi.awdlEnabled && gWifi.awdlVdevUp && gWifi.awdlVht80 && !gWifi.awdlPark.parked && wifiAwdlCenterMhz(gWifi.awdlFreqMhz) == 0u) {
        const bool ok = wifiAwdlRecoverVdev();
        sm8845_usbcon_printf("[awdl] vdev 1 to 20 MHz: en0=%u awdl=%u ok=%u\r\n", gWifi.connFreqMhz, gWifi.awdlFreqMhz, ok ? 1u : 0u);
        nowMs = wifiNowMs();
    }

    // Self-healing watchdog: if WPSS discards consecutive vdev 1 Mgmt TX frames (e.g., after off-channel scan completion),
    // cleanly bounce VDEV_DOWN->STOP->START->UP in-place while preserving peers & service TLVs! See AwdlRestarts for how many.
    const uint64_t tclArrivedMs = __atomic_load_n(&gWifi.awdlTclArrivedMs, __ATOMIC_RELAXED);
    const uint64_t arrivedMs = gWifi.awdlUni.arrivedMs > tclArrivedMs ? gWifi.awdlUni.arrivedMs : tclArrivedMs;
    // While parked the refused frames are those of the visits; wifiAwdlParkStep() brings vdev 1 back for them instead.
    if (!gWifi.awdlPark.parked && gWifi.awdlRestarts.due(gWifi.awdlMgmt.refused, gWifi.awdlMgmt.ok, gWifi.awdlDataTxMode == kAwdlTxModeRing, nowMs, arrivedMs,
                              gWifi.awdlUni.tune.busyMs)) {
        uint32_t prevErrs = gWifi.awdlMgmt.refused;
        bool ok = wifiAwdlRecoverVdev();
        sm8845_usbcon_printf("[awdl] auto-recover vdev1 #%u after %u consec mgmtTx errs -> ok=%u\r\n",
                             gWifi.awdlRecoverCount, prevErrs, ok ? 1u : 0u);
        nowMs = wifiNowMs();
    }

    // While parked nothing but the visits goes out; whatever wants to send ends the park first (AwdlPark::blocker()).
    wifiAwdlParkStep(nowMs);
    if (gWifi.awdlPark.parked) {
        nowMs = wifiNowMs();
        wifiAwdlParkTick(nowMs);
        wifiAwdlHousekeeping(nowMs);
        return;
    }

    wifiAwdlAddbaResend(nowMs);

    const bool crossChan = wifiAwdlCrossChan();
    const AwdlWorkerPaths paths = awdlWorkerPaths(gWifi.awdlDataTxMode, crossChan);
    const bool useOffchanNow = paths.deferOffchan;
    wifiAwdlCheckRateCtrl(nowMs);

    // A frame in mode 2, and unicast on a shared channel, takes the ring too.
    wifiAwdlRebuildKicked(paths.ringInUse, nowMs);

    // 3c. Flush deferred unicast data frames as soon as their device enters our channel, in order for each device
    if (paths.direct) {
        wifiAwdlFlushDirect(wifiNowMs());
    } else if (gWifi.lock && __atomic_load_n(&gWifi.awdlDefer.count, __ATOMIC_RELAXED) > 0u) {
        const uint32_t maxDeferPass = useOffchanNow ? 8u : 128u;
        for (uint32_t pass = 0; pass < maxDeferPass; ++pass) {
            if (useOffchanNow) {
                if (!gWifi.disableCreditFlow && gWifi.wmiTxCredits < 1u) {
                    wmiDrainEvents(8u, false);
                    if (gWifi.wmiTxCredits < 1u) break;
                }
                if (ceTxFreeSlots(gWifi.ce3) < 8u || !wifiAwdlHasFreeOffchanSlot()) break;
            }
            uint16_t flen = 0u;
            bool timedOut = false;
            bool got = false;
            IOLockLock(gWifi.lock);
            uint64_t cntvct = 0u;
            __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
            const int buf = gWifi.awdlDefer.take(nowMs, [&](const uint8_t *dst) {
                return useOffchanNow || wifiAwdlMayRingAt(dst, cntvct); // the test of tx_eth()
            }, &timedOut);
            if (buf >= 0) {
                const auto &q = gWifi.awdlDeferQ[buf];
                flen = q.len;
                got = flen >= opd2515_awdl::kAwdlRawDataHdrLen && flen <= sizeof(gWifi.awdlTxRawBuf);
                if (got) memcpy(gWifi.awdlTxRawBuf, q.frame, flen);
            }
            IOLockUnlock(gWifi.lock);
            if (!got) break;
            bool txOk = useOffchanNow ? wifiTxAwdlRawOffchan(gWifi.awdlTxRawBuf, flen)
                                      : (wifiTxAwdlRawTcl(gWifi.awdlTxRawBuf, flen) == 0);
            if (txOk) {
                if (timedOut) gWifi.awdlDeferTimeout++;
                else gWifi.awdlDeferFlush++;
            } else {
                break;
            }
        }
    }

    // 4. Drain queued HW peer creations (AST + REO + ASSOC + AUTHORIZE)
    if (gWifi.lock) {
        uint8_t reqMac[6] = {};
        bool havePeerReq = false;
        IOLockLock(gWifi.lock);
        for (uint32_t i = 0; i < 4u; ++i) {
            if (gWifi.pendAwdlPeerReq[i].used) {
                memcpy(reqMac, gWifi.pendAwdlPeerReq[i].mac, 6u);
                gWifi.pendAwdlPeerReq[i].used = false;
                havePeerReq = true;
                break;
            }
        }
        IOLockUnlock(gWifi.lock);
        if (havePeerReq) wifiEnsureAwdlHwPeerWorker(reqMac);
    }

    // 5. Drain queued outbound Action frames from wifip2pd
    if (gWifi.lock) {
        for (uint32_t pass = 0; pass < 4u; ++pass) {
            uint8_t dst[6] = {};
            uint32_t freq = 0u;
            uint16_t len = 0u;
            bool got = false;
            IOLockLock(gWifi.lock);
            for (uint32_t i = 0; i < 4u; ++i) {
                if (gWifi.pendAwdlActTx[i].used) {
                    memcpy(dst, gWifi.pendAwdlActTx[i].dst, 6u);
                    freq = gWifi.pendAwdlActTx[i].freq;
                    len = gWifi.pendAwdlActTx[i].len;
                    if (len <= sizeof(gWifi.awdlTxRawBuf)) memcpy(gWifi.awdlTxRawBuf, gWifi.pendAwdlActTx[i].body, len);
                    gWifi.pendAwdlActTx[i].used = false;
                    got = (len >= 16u && len <= sizeof(gWifi.awdlTxRawBuf));
                    break;
                }
            }
            IOLockUnlock(gWifi.lock);
            if (!got) break;
            (void)wifiAwdlSendRawActionBody(dst, freq, gWifi.awdlTxRawBuf, len);
        }
    }

    // 6. Drain queued WMI_OFFCHAN_DATA_TX (0x7009) circular FIFO ring (paced by HTC credits >= 1, CE3 free >= 8, 32 slots)
    if (gWifi.lock && gWifi.awdlOffTxCount > 0u) {
        for (uint32_t s = 0; s < kAwdlOffchanBufCount; ++s) {
            if (gWifi.awdlOffSlotBusy[s] && nowMs >= gWifi.awdlOffSlotSentMs[s] &&
                (nowMs - gWifi.awdlOffSlotSentMs[s]) >= 2000u) {
                gWifi.awdlOffSlotBusy[s] = false;
            }
        }
        for (uint32_t pass = 0; pass < 8u; ++pass) {
            if (!gWifi.disableCreditFlow && gWifi.wmiTxCredits < 1u) {
                wmiDrainEvents(8u, false);
                if (gWifi.wmiTxCredits < 1u) break;
            }
            if (ceTxFreeSlots(gWifi.ce3) < 8u || !wifiAwdlHasFreeOffchanSlot()) break;
            uint16_t len = 0u;
            bool got = false;
            IOLockLock(gWifi.lock);
            if (gWifi.awdlOffTxCount > 0u) {
                auto &q = gWifi.pendAwdlOffTx[gWifi.awdlOffTxHead];
                len = q.len;
                if (len <= sizeof(gWifi.awdlTxRawBuf)) memcpy(gWifi.awdlTxRawBuf, q.frame, len);
                gWifi.awdlOffTxHead = (gWifi.awdlOffTxHead + 1u) & (WifiCtrlState::kAwdlOffTxQSize - 1u);
                gWifi.awdlOffTxCount--;
                got = (len >= opd2515_awdl::kAwdlRawDataHdrLen && len <= sizeof(gWifi.awdlTxRawBuf));
            }
            IOLockUnlock(gWifi.lock);
            if (!got) break;
            if (!wifiTxAwdlRawOffchan(gWifi.awdlTxRawBuf, len)) break;
        }
    }

    // 6b. Cross-channel unicast, after the group frames above so that a transfer does not take their credits
    wifiAwdlUniRelease(paths.queueOffchan);

    // 7. AW-slot-aligned MIF/PSF TX + MCC cross-channel floor & idle throttle (prevents WMI_MGMT_TX status=1 storms!)
    const bool awdlDataActive = (gWifi.awdlLastDataMs != 0u && nowMs >= gWifi.awdlLastDataMs &&
                                 (nowMs - gWifi.awdlLastDataMs) < 3000u);
    const bool en0DataActive  = (gWifi.en0LastDataMs != 0u && nowMs >= gWifi.en0LastDataMs &&
                                 (nowMs - gWifi.en0LastDataMs) < 1500u);
    const bool throttleIdleMcc = crossChan && !awdlDataActive;
    const uint32_t minPsfMs      = crossChan ? 200u : 80u;
    const uint32_t psfIntervalMs = throttleIdleMcc ? (en0DataActive ? 1000u : 500u) : (crossChan ? 250u : 110u);

    bool enteredMasterSlot = false;
    if ((!throttleIdleMcc || gWifi.awdlIdleMif) && !gWifi.awdl.isMaster && gWifi.awdl.hasMasterSyncPhase) {
        uint64_t cntvct = 0u;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
        uint64_t nowTsf = gWifi.awdl.clock.calibrated ? gWifi.awdl.clock.nowTsfUs(cntvct) : (nowMs * 1000ULL);
        uint8_t curCh = opd2515_awdl::freqMhzToChan(gWifi.awdlFreqMhz);
        uint8_t slot = gWifi.awdl.currentChanSeqSlot(nowTsf, nullptr);
        if (slot != gWifi.awdlLastAlignedSlot) {
            gWifi.awdlLastAlignedSlot = slot;
            if (gWifi.awdl.isPeerOnChanNow(gWifi.awdl.topMaster, nowTsf, curCh)) {
                enteredMasterSlot = true;
            }
        }
    }
    // An idle interface answers near devices only: in a busy place some device is heard all the time.
    const uint8_t heard = throttleIdleMcc ? WifiCtrlState::kAwdlHeardNear : WifiCtrlState::kAwdlHeardAny;
    if (nowMs >= gWifi.awdlLastMifTxMs &&
        awdlShouldSendMif(crossChan, !awdlDataActive, en0DataActive, gWifi.awdlIdleMif, (gWifi.awdlHeard & heard) != 0u,
                          enteredMasterSlot, nowMs - gWifi.awdlLastMifTxMs)) {
        gWifi.awdlHeard = 0u;
        gWifi.awdlLastMifTxMs = nowMs;
        (void)wifiAwdlSendAction(opd2515_awdl::kAwdlSubtypeMif);
    }
    if ((!throttleIdleMcc && enteredMasterSlot && nowMs >= gWifi.awdlLastPsfTxMs && nowMs - gWifi.awdlLastPsfTxMs >= minPsfMs) ||
        (nowMs >= gWifi.awdlLastPsfTxMs && nowMs - gWifi.awdlLastPsfTxMs >= psfIntervalMs)) {
        gWifi.awdlLastPsfTxMs = nowMs;
        (void)wifiAwdlSendAction(opd2515_awdl::kAwdlSubtypePsf);
    }
    wifiAwdlHousekeeping(nowMs);
}

void wifiDoDisconnect() {
    gWifi.linkCheck.stop();
    gWifi.saQuerySent = false;
    gWifi.groupKeys.stop();
    gWifi.groupWatch.leave();
    // Send clean 802.11 Deauth (reason 3 = DEAUTH_LEAVING) before teardown so AP clears STA state cleanly
    if (gWifi.vdevUp && gWifi.peerCreated) {
        const bool pmfProt = gWifi.connPmf && gWifi.wpa2.hasPtk;
        uint32_t dlen = opd2515_wpa2::buildDeauthFrame(gWifi.mgmtFrameBuf, sizeof(gWifi.mgmtFrameBuf),
                                         gWifi.macAddr, gWifi.connBssid, 3u, gWifi.mgmtSeqNum++, pmfProt);
        if (dlen > 0u) {
            (void)wifiSendMgmtFrame(gWifi.mgmtFrameBuf, dlen, 0u);
            IOSleep(15);
            wmiDrainEvents(8u, false);
        }
    }
    // Stock order: VDEV_STOP (wait 0x5002) -> VDEV_DOWN -> PEER_DELETE (wait 0x6007)
    if (gWifi.vdevStarted) {
        gWifi.gotVdevStopped = false;
        uint8_t sbuf[0x0cu];
        buildWmiVdevStopCmd(sbuf, 0u);
        (void)wmiSendCmd(kWmiCmdVdevStop, sbuf, sizeof(sbuf));
        for (uint32_t ms = 0; ms < 600u && !gWifi.gotVdevStopped; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (!gWifi.gotVdevStopped) {
            gWifi.vdevStopTimeoutCnt++;
            sm8845_usbcon_printf("[wifi] WARNING: VDEV_STOP timeout (cnt=%u)\r\n", gWifi.vdevStopTimeoutCnt);
        }
        gWifi.vdevStarted = false;
    }
    if (gWifi.vdevUp) {
        uint8_t dbuf[8];
        buildWmiVdevDownCmd(dbuf, 0u);
        (void)wmiSendCmd(kWmiCmdVdevDown, dbuf, 8u);
        gWifi.vdevUp = false;
    }
    if (gWifi.peerCreated) {
        gWifi.gotPeerDeleteResp = false;
        uint8_t pbuf[0x14u];
        buildWmiPeerDeleteCmd(pbuf, 0u, gWifi.connBssid);
        (void)wmiSendCmd(kWmiCmdPeerDelete, pbuf, sizeof(pbuf));
        for (uint32_t ms = 0; ms < 600u && !gWifi.gotPeerDeleteResp; ms += 5u) {
            wmiDrainEvents(8u, false);
            IOSleep(5);
        }
        if (!gWifi.gotPeerDeleteResp) {
            gWifi.peerDelTimeoutCnt++;
            sm8845_usbcon_printf("[wifi] WARNING: PEER_DELETE timeout (cnt=%u)\r\n", gWifi.peerDelTimeoutCnt);
        }
        gWifi.peerCreated = false;
    }
    gWifi.staReoPool.releaseAll();
    gWifi.staState = gWifi.vdevCreated ? OPD_STA_IDLE : OPD_STA_OFF;
    memset(&gWifi.wpa2, 0, sizeof(gWifi.wpa2));
    memset(&gWifi.sae, 0, sizeof(gWifi.sae));
    memset(gWifi.connSsid, 0, sizeof(gWifi.connSsid));
    memset(gWifi.connBssid, 0, sizeof(gWifi.connBssid));
    gWifi.connSsidLen = 0u;
    gWifi.connFreqMhz = 0u;
    gWifi.connAid = 0u;
    gWifi.connEnterprise = false;
    gWifi.connAkm = opd2515_wpa2::kRsnAkmPsk;
    gWifi.enterpriseMskPending = false;
    gWifi.enterpriseMskReady = false;
    gWifi.enterpriseMskLen = 0u;
    memset(gWifi.enterprisePmk, 0, sizeof(gWifi.enterprisePmk));
    gWifi.connPmf = false;
    gWifi.connH2e = false;
    gWifi.connHasAkmPsk = false;
    gWifi.connHe = false;
    gWifi.connHe160 = false;
    gWifi.connHasHeCap = false;
    gWifi.connHeCap = {};
    gWifi.connHeOps = 0u;
    gWifi.connBwMhz = 20u;
    gWifi.saeRxState = 0u;
    __atomic_store_n(&gWifi.staPsEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.pendDisconnect, false, __ATOMIC_RELEASE);
}

// Run WPA3-SAE Dragonfly (P-256 Group 19) Commit + Confirm exchange on vdev 0 (noinline to keep wifiDoConnect stack <= 512 B)
__attribute__((noinline))
bool wifiRunSaeAuth(const PendingConnectReq &req, bool useH2e) {
    uint8_t entropy[64] = {};
    uint64_t t0 = mach_absolute_time();
    uint64_t t1 = wifiNowMs();
    uint64_t s[4] = { t0, t1, static_cast<uint64_t>(gWifi.mgmtDescSeq) ^ 0x5a31u, t0 ^ (t1 << 13) };
    opd2515_sae::hmacSha256(gWifi.macAddr, 6u, reinterpret_cast<const uint8_t *>(s), sizeof(s), gWifi.connBssid, 6u, entropy);
    opd2515_sae::hmacSha256(gWifi.connBssid, 6u, entropy, 32u, reinterpret_cast<const uint8_t *>(s), sizeof(s), entropy + 32u);

    if (!opd2515_sae::saeInit(&gWifi.sae, gWifi.macAddr, gWifi.connBssid,
                              gWifi.connSsid, gWifi.connSsidLen,
                              reinterpret_cast<const uint8_t *>(req.pass), req.passLen,
                              useH2e, entropy)) {
        memset(entropy, 0, sizeof(entropy));
        sm8845_usbcon_printf("[wifi] SAE init failed (h2e=%u)\r\n", useH2e ? 1u : 0u);
        return false;
    }
    memset(entropy, 0, sizeof(entropy));

    // Commit phase (supports up to 3 TX retries + Anti-Clogging token retry)
    bool commitDone = false;
    for (unsigned attempt = 0; attempt < 4u && !commitDone; ++attempt) {
        gWifi.saeRxState = 0u;
        uint32_t flen = opd2515_sae::saeBuildCommitFrame(
            &gWifi.sae, gWifi.mgmtFrameBuf, sizeof(gWifi.mgmtFrameBuf), gWifi.mgmtSeqNum++);
        if (!flen || !wifiSendMgmtFrame(gWifi.mgmtFrameBuf, flen, 0u)) break;
        for (uint32_t ms = 0; ms < 600u && gWifi.saeRxState == 0u; ms += 2u) {
            wmiDrainEvents(16u, false);
            IOSleep(2);
        }
        if (gWifi.saeRxState == 2u) {
            commitDone = true;
        } else if (gWifi.saeRxState == 1u) {
            // Anti-Clogging token received: immediately retry Commit with token
            continue;
        } else if (gWifi.saeRxState == 4u) {
            return false;
        }
    }
    if (!commitDone || gWifi.saeConfirmTxLen < 64u) return false;

    // Confirm phase (up to 3 TX attempts)
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        gWifi.saeRxState = 0u;
        if (!wifiSendMgmtFrame(gWifi.saeConfirmTxBuf, gWifi.saeConfirmTxLen, 0u)) break;
        for (uint32_t ms = 0; ms < 600u && gWifi.saeRxState == 0u; ms += 2u) {
            wmiDrainEvents(16u, false);
            IOSleep(2);
        }
        if (gWifi.saeRxState == 3u) return true;
        if (gWifi.saeRxState == 4u) return false;
    }
    return false;
}

__attribute__((noinline))
bool wifiInitWpaKeySession(const PendingConnectReq &req, const uint8_t *saePmk) {
    uint8_t pmk[32] = {};
    if (saePmk) {
        memcpy(pmk, saePmk, 32u);
    } else if (!deriveWpa2Pmk(reinterpret_cast<const uint8_t *>(req.pass), req.passLen,
                              gWifi.connSsid, gWifi.connSsidLen, pmk)) {
        return false;
    }
    uint8_t snonce[32] = {};
    uint64_t seed[3] = { mach_absolute_time(), wifiNowMs(), static_cast<uint64_t>(gWifi.mgmtDescSeq) };
    opd2515_sae::hmacSha256(gWifi.macAddr, 6u, reinterpret_cast<const uint8_t *>(seed), sizeof(seed),
                            gWifi.connBssid, 6u, snonce);
    wpa2InitSession(&gWifi.wpa2, gWifi.macAddr, gWifi.connBssid, pmk, snonce,
                    gWifi.connGroupCipher, gWifi.connAkm, gWifi.connPmf, gWifi.connH2e);
    gWifi.wpa2.rsnCapOverride = gWifi.connRsnCap;
    memset(pmk, 0, sizeof(pmk));
    return true;
}

// macOS eapolclient performs PEAP/EAP and supplies the 64-byte MSK through
// Apple80211 SET(CIPHER_KEY). RSN PMK is MSK[0..31]; arm the same software
// 4-way engine used by PSK so M1..M4 and WMI key installation are reused.
extern "C" int opd2515_wifi_set_enterprise_msk(const uint8_t *descriptor, uint32_t descriptorLen) {
    if (!descriptor || descriptorLen < 0x34u) return EINVAL;
    uint32_t keyLength = 0u;
    memcpy(&keyLength, descriptor + 4u, sizeof(keyLength));
    if (keyLength < 32u || keyLength > 64u || descriptorLen < 0x10u + keyLength) return EINVAL;

    uint8_t pmk[32] = {};
    memcpy(pmk, descriptor + 0x10u, sizeof(pmk));

    wifiEnsureLocks();
    if (gWifi.lock) IOLockLock(gWifi.lock);
    // This ABI is only meaningful while the enterprise L2 association is waiting
    // for the RSN 4-way handshake.  Do not let a generic CIPHER_KEY setter touch
    // a personal WPA2/WPA3 session or a disconnected/up session.
    if (!gWifi.connEnterprise || gWifi.staState != OPD_STA_KEYS) {
        if (gWifi.lock) IOLockUnlock(gWifi.lock);
        memset(pmk, 0, sizeof(pmk));
        sm8845_usbcon_printf("[wifi] ENTERPRISE MSK rejected enterprise=%u state=%u\r\n",
                             gWifi.connEnterprise ? 1u : 0u, static_cast<uint32_t>(gWifi.staState));
        return EPERM;
    }
    // One MSK arms one RSN session. Reject a second CIPHER_KEY write (retry or
    // a rogue client) instead of re-arming/overwriting the PMK mid-handshake.
    if (gWifi.enterpriseMskPending || gWifi.enterpriseMskReady) {
        if (gWifi.lock) IOLockUnlock(gWifi.lock);
        memset(pmk, 0, sizeof(pmk));
        sm8845_usbcon_printf("[wifi] ENTERPRISE MSK duplicate write rejected (pending=%u ready=%u)\r\n",
                             gWifi.enterpriseMskPending ? 1u : 0u,
                             gWifi.enterpriseMskReady ? 1u : 0u);
        return EBUSY;
    }
    memcpy(gWifi.enterprisePmk, pmk, sizeof(gWifi.enterprisePmk));
    gWifi.enterpriseMskLen = keyLength;
    gWifi.enterpriseMskPending = true;
    gWifi.enterpriseMskReady = false;
    if (gWifi.lock) IOLockUnlock(gWifi.lock);
    memset(pmk, 0, sizeof(pmk));
    sm8845_usbcon_printf("[wifi] ENTERPRISE MSK queued len=%u akm=%u\r\n", keyLength, gWifi.connAkm);
    return 0;
}

extern "C" bool opd2515_wifi_enterprise_msk_window_open(void) {
    bool open = false;
    wifiEnsureLocks();
    if (gWifi.lock) IOLockLock(gWifi.lock);
    open = gWifi.connEnterprise && gWifi.staState == OPD_STA_KEYS;
    if (gWifi.lock) IOLockUnlock(gWifi.lock);
    return open;
}

__attribute__((noinline))
void wifiDoConnect(const PendingConnectReq &req) {
    if (gWifi.only20Unproven && gWifi.joinOnly20) {
        // The last one was refused or did not get its keys. Some APs may not take it, and the network must stay reachable.
        gWifi.joinOnly20 = false;
        sm8845_usbcon_printf("[wifi] JOIN: failed with 20 MHz only, this one uses the full width\r\n");
    }
    gWifi.only20Unproven = gWifi.connOnly20 = false;
    gWifi.staBaForJoin = __atomic_load_n(&gWifi.allowStaBa, __ATOMIC_ACQUIRE);
    gWifi.rxAddbaLogged = 0u;
    uint8_t  failStage  = OPD_JSTG_NONE;
    uint16_t failStatus = 0u;
    int      failRes    = OPD_WIFI_RES_FAIL;
    gWifi.activeConnGen = req.gen;
    if (!gWifi.vdevCreated && !wifiRunWmiInitAndVdev()) {
        opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_INIT, 1u, 0u, 0u, 0u, 0u, req.ssid, req.ssidLen);
        gWifi.lastConnResult = OPD_WIFI_RES_FAIL;
        __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
        if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_FAIL);
        return;
    }
    // Stop any in-flight scan cleanly via WMI_STOP_SCAN_CMDID so VDEV_START never collides off-channel
    if (gWifi.scanActive) {
        wifiStopActiveScan(800u);
    }
    if (gWifi.vdevUp || gWifi.peerCreated || gWifi.vdevStarted) wifiDoDisconnect();
    else __atomic_store_n(&gWifi.pendDisconnect, false, __ATOMIC_RELEASE);

    uint64_t ageMs = 0;
    auto findMatchingAp = [&]() -> int {
        if (gWifi.lock) IOLockLock(gWifi.lock);
        if (!gWifi.aps) {
            if (gWifi.lock) IOLockUnlock(gWifi.lock);
            return -1;
        }
        const uint64_t nowMs = wifiNowMs();
        const int found = opd2515_a80211::selectJoinBss(gWifi.aps, gWifi.numAps, req.ssid, req.ssidLen,
                                                       req.hasBssid ? req.bssid : nullptr, nowMs);
        if (found >= 0) {
            const Opd2515WifiBss &ap = gWifi.aps[found];
            ageMs = nowMs - ap.lastSeenMs;
            memcpy(gWifi.connBssid, ap.bssid, 6u);
            gWifi.eapolFrom.joins();
            // The SSID matches or the pinned AP is hidden. Use the request for association and PMK derivation.
            memcpy(gWifi.connSsid, req.ssid, req.ssidLen);
            gWifi.connSsidLen = req.ssidLen;
            gWifi.connFreqMhz = ap.freqMhz ? ap.freqMhz : 2412u;
            gWifi.connRssiDbm = ap.rssiDbm;
            gWifi.connCaps    = ap.caps ? ap.caps : 0x0431u;
            gWifi.connBeaconInt = ap.beaconInt ? ap.beaconInt : 100u;
            auto sec = opd2515_wpa2::parseApSecurity(ap.ie, ap.ieLen);
            const bool enterpriseEap = sec.hasAkmEap && req.passLen == 0u;
            gWifi.connEnterprise = enterpriseEap;
            gWifi.enterpriseMskPending = false;
            gWifi.enterpriseMskReady = false;
            gWifi.enterpriseMskLen = 0u;
            memset(gWifi.enterprisePmk, 0, sizeof(gWifi.enterprisePmk));
            gWifi.connWpa2    = (req.passLen > 0u) || ((ap.secFlags & 12u) != 0u) || sec.hasRsn;
            gWifi.connGroupCipher = sec.groupCipher;
            gWifi.connHasAkmPsk   = sec.hasAkmPsk || (!sec.hasAkmSae && !enterpriseEap);
            gWifi.connHasAppleIe  = sec.hasAppleIe;
            gWifi.connApMfpr      = sec.mfpr;
            const bool is5gBand = (gWifi.connFreqMhz >= 4900u);
            gWifi.connOnly20  = is5gBand && gWifi.joinOnly20;
            gWifi.connVht80   = is5gBand && !gWifi.connOnly20 && sec.hasVht80 && (vht80CenterFreqMhz(gWifi.connFreqMhz) != 0u);
            gWifi.connHe       = gWifi.heEnabled && sec.hasHe;
            gWifi.connHasHeCap = sec.hasHeCap;
            gWifi.connHeCap    = { sec.heMacCap0, sec.heMacCap1, { sec.hePhyCap[0], sec.hePhyCap[1], sec.hePhyCap[2] } };
            gWifi.connHeOps    = sec.hasHeOp ? sec.heOps : 0u;
            gWifi.connHe160   = gWifi.connHe && is5gBand && !gWifi.connOnly20 && sec.hasHe160 &&
                                (he160CenterFreqMhz(gWifi.connFreqMhz) != 0u);
            // Select AKM & PMF. Enterprise EAP leaves authentication to macOS
            // eapolclient; the MSK is injected later through CIPHER_KEY.
            if (enterpriseEap) {
                gWifi.connAkm = opd2515_wpa2::kRsnAkmEap;
                gWifi.connPmf = sec.mfpc && sec.mfpr;
                gWifi.connH2e = false;
                sm8845_usbcon_printf("[wifi] ENTERPRISE 802.1X AKM=EAP mfpc=%u mfpr=%u\r\n",
                                     sec.mfpc ? 1u : 0u, sec.mfpr ? 1u : 0u);
            } else if (gWifi.connWpa2 && gWifi.saeEnabled && sec.hasAkmSae && !req.isRawPmk && req.passLen > 0u) {
                gWifi.connAkm = opd2515_wpa2::kRsnAkmSae;
                gWifi.connPmf = true;
                gWifi.connH2e = sec.hasH2e;
            } else if (gWifi.connWpa2 && sec.hasAkmPskSha256 && sec.mfpr) {
                gWifi.connAkm = opd2515_wpa2::kRsnAkmPskSha256;
                gWifi.connPmf = true;
                gWifi.connH2e = false;
            } else {
                gWifi.connAkm = opd2515_wpa2::kRsnAkmPsk;
                gWifi.connPmf = gWifi.connWpa2 && sec.mfpc && sec.mfpr;
                gWifi.connH2e = false;
            }
            // Match AppleBCMWLANJoinAdapter::adjustMfp + QCA stock trace 01.
            // The parser/QCA trace labels the 0x0080 RSN-cap bit as MFPC and
            // 0x0040 as MFPR in this tree.  Advertise PMF only when the full
            // PMF path is enabled; otherwise clear the capability bit so the
            // AssocReq cannot claim BIP/PMF support without the WMI peer flags.
            if (enterpriseEap) {
                gWifi.connRsnCap = opd2515_wpa2::enterpriseRsnCapForPmf(gWifi.connPmf, sec.mfpr);
            } else {
                gWifi.connRsnCap = gWifi.connPmf ? (gWifi.connApMfpr ? 0x00ccu : 0x008cu) : 0xffffu;
            }
            gWifi.connBwMhz = gWifi.connHe160 ? 160u : (gWifi.connVht80 ? 80u : 20u);
        }
        if (gWifi.lock) IOLockUnlock(gWifi.lock);
        return found;
    };

    int bestIdx = findMatchingAp();
    if (bestIdx < 0) {
        sm8845_usbcon_printf("[wifi] JOIN: no fresh match hasBssid=%u, trying directed scan\r\n",
                             req.hasBssid ? 1u : 0u);
        if (wifiStartScanHw(req.ssid, req.ssidLen, nullptr, 0u)) {
            for (uint32_t ms = 0; ms < 4500u && gWifi.scanActive; ms += 5u) {
                wmiDrainEvents(16u, false);
                IOSleep(5);
            }
            if (gWifi.scanActive) wifiStopActiveScan(500u);
        }
        bestIdx = findMatchingAp();
    }

    if (bestIdx < 0) {
        sm8845_usbcon_printf("[wifi] JOIN: NOT_FOUND hasBssid=%u cached=%u\r\n",
                             req.hasBssid ? 1u : 0u, gWifi.numAps);
        opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_NOT_FOUND, static_cast<uint16_t>(gWifi.numAps),
                           0u, 0u, 0u, 0u, req.ssid, req.ssidLen);
        gWifi.lastConnResult = OPD_WIFI_RES_TIMEOUT;
        gWifi.staState = OPD_STA_IDLE;
        __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
        if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_TIMEOUT);
        return;
    }

    const bool is5g = gWifi.connFreqMhz >= 4900u;
    gWifi.only20Unproven = gWifi.connOnly20;
    sm8845_usbcon_printf("[wifi] JOIN: fresh match hasBssid=%u ageMs=%llu freq=%u rssi=%d "
                         "bw=%u he=%u heOps=0x%08x(col=%u) hePhy=0x%08x/0x%08x akm=%u pmf=%u h2e=%u grp=%u psk=%u apple=%u rsnCap=0x%04x\r\n",
                         req.hasBssid ? 1u : 0u, static_cast<unsigned long long>(ageMs),
                         gWifi.connFreqMhz, gWifi.connRssiDbm, gWifi.connBwMhz, gWifi.connHe ? 1u : 0u,
                         gWifi.connHeOps, (gWifi.connHeOps >> 24) & 0x3fu,
                         gWifi.connHasHeCap ? gWifi.connHeCap.phyCap[0] : 0u,
                         gWifi.connHasHeCap ? gWifi.connHeCap.phyCap[1] : 0u,
                         gWifi.connAkm, gWifi.connPmf ? 1u : 0u, gWifi.connH2e ? 1u : 0u,
                         gWifi.connGroupCipher, gWifi.connHasAkmPsk ? 1u : 0u,
                         gWifi.connHasAppleIe ? 1u : 0u,
                         static_cast<uint32_t>(gWifi.connRsnCap));

    // Pre-check passphrase & derive WPA2-PSK PMK up front (WPA3-SAE derives PMK during Auth below).
    // Enterprise EAP has no PSK: eapolclient performs EAP and later injects the MSK/PMK.
    if (gWifi.connWpa2 && !gWifi.connEnterprise) {
        if (req.passLen == 0u) {
            sm8845_usbcon_printf("[wifi] JOIN: AP requires WPA2/WPA3 passphrase!\r\n");
            opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_NO_PASS, 0u, gWifi.connFreqMhz, gWifi.connAkm,
                               0u, 0u, gWifi.connSsid, gWifi.connSsidLen);
            gWifi.lastConnResult = OPD_WIFI_RES_BAD_KEY;
            gWifi.staState = OPD_STA_IDLE;
            __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
            if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_BAD_KEY);
            return;
        }
        if (gWifi.connAkm != opd2515_wpa2::kRsnAkmSae && !wifiInitWpaKeySession(req, nullptr)) {
            sm8845_usbcon_printf("[wifi] JOIN: PMK derivation failed!\r\n");
            opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_PMK, 0u, gWifi.connFreqMhz, gWifi.connAkm,
                               0u, 0u, gWifi.connSsid, gWifi.connSsidLen);
            gWifi.lastConnResult = OPD_WIFI_RES_BAD_KEY;
            gWifi.staState = OPD_STA_IDLE;
            __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
            if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_BAD_KEY);
            return;
        }
    }

    // Step 1: WMI_PEER_CREATE (0x6001) -> wait WMI_PEER_CREATE_CONF (0x601a)
    {
        gWifi.gotPeerCreateConf = false;
        gWifi.peerCreateStatus = 0xffu;
        uint8_t pbuf[0x2cu];
        buildWmiPeerCreateCmd(pbuf, 0u, gWifi.connBssid, 0u);
        if (!wmiSendCmd(kWmiCmdPeerCreate, pbuf, sizeof(pbuf))) {
            failStage = OPD_JSTG_PEER_CREATE; failStatus = 0xfffdu; failRes = OPD_WIFI_RES_FAIL;
            goto fail_join;
        }
        gWifi.peerCreated = true;
        for (uint32_t ms = 0; ms < 500u && !gWifi.gotPeerCreateConf; ms += 2u) {
            wmiDrainEvents(8u, false);
            IOSleep(2);
        }
        if (!gWifi.gotPeerCreateConf || gWifi.peerCreateStatus != 0u) {
            sm8845_usbcon_printf("[wifi] JOIN: PEER_CREATE failed (got=%u st=%u)\r\n",
                                 gWifi.gotPeerCreateConf ? 1u : 0u, gWifi.peerCreateStatus);
            failStage = OPD_JSTG_PEER_CREATE;
            failStatus = static_cast<uint16_t>(gWifi.gotPeerCreateConf ? gWifi.peerCreateStatus : 0xfffeu);
            failRes = gWifi.gotPeerCreateConf ? OPD_WIFI_RES_FAIL : OPD_WIFI_RES_TIMEOUT;
            goto fail_join;
        }
    }

    // Step 2: WMI_VDEV_START_REQUEST (0x5003) with cascading fallback: HE160 -> HE80 -> VHT80 -> HT20
    {
        auto tryVdevStart = [&](uint32_t mode, uint32_t cf1, uint32_t cf2) -> bool {
            gWifi.gotVdevStartResp = false;
            gWifi.vdevStartStatus = 0xffu;
            buildWmiVdevStartCmd(gWifi.wmiTlvBuf, 0u, gWifi.connFreqMhz, mode, gWifi.connSsid, gWifi.connSsidLen,
                                 gWifi.connBeaconInt, 0u, cf1, cf2, (mode >= 16u) ? gWifi.connHeOps : 0u, gWifi.connPmf);
            if (!wmiSendCmd(kWmiCmdVdevStart, gWifi.wmiTlvBuf, 0xc0u)) return false;
            for (uint32_t ms = 0; ms < 1500u && !gWifi.gotVdevStartResp; ms += 2u) {
                wmiDrainEvents(8u, false);
                IOSleep(2);
            }
            return gWifi.gotVdevStartResp && gWifi.vdevStartStatus == 0u;
        };
        const uint32_t cf80  = vht80CenterFreqMhz(gWifi.connFreqMhz);
        const uint32_t cf160 = he160CenterFreqMhz(gWifi.connFreqMhz);
        bool started = false;
        if (gWifi.connHe160 && cf80 != 0u && cf160 != 0u) {
            started = tryVdevStart(kWmiPhyMode11axHe160, cf80, cf160);
            if (started) {
                gWifi.connBwMhz = 160u;
            } else {
                sm8845_usbcon_printf("[wifi] JOIN: VDEV_START HE160(%u/%u/%u) st=%u -> fallback HE80\r\n",
                                     gWifi.connFreqMhz, cf80, cf160, gWifi.vdevStartStatus);
                gWifi.connHe160 = false;
            }
        }
        if (!started && gWifi.connHe && gWifi.connVht80 && cf80 != 0u) {
            started = tryVdevStart(kWmiPhyMode11axHe80, cf80, 0u);
            if (started) {
                gWifi.connBwMhz = 80u;
            } else {
                sm8845_usbcon_printf("[wifi] JOIN: VDEV_START HE80(%u/%u) st=%u -> fallback VHT80\r\n",
                                     gWifi.connFreqMhz, cf80, gWifi.vdevStartStatus);
                gWifi.connHe = false;
            }
        }
        if (!started && gWifi.connHe && !gWifi.connVht80) {
            const uint32_t he20Mode = is5g ? kWmiPhyMode11axHe20 : kWmiPhyMode11axHe20_2g;
            started = tryVdevStart(he20Mode, 0u, 0u);
            if (started) {
                gWifi.connBwMhz = 20u;
            } else {
                sm8845_usbcon_printf("[wifi] JOIN: VDEV_START HE20(%u, m=%u) st=%u -> fallback HT20\r\n",
                                     gWifi.connFreqMhz, he20Mode, gWifi.vdevStartStatus);
                gWifi.connHe = false;
            }
        }
        if (!started && gWifi.connVht80 && cf80 != 0u) {
            started = tryVdevStart(kWmiPhyMode11acVht80, cf80, 0u);
            if (started) {
                gWifi.connBwMhz = 80u;
            } else {
                sm8845_usbcon_printf("[wifi] JOIN: VDEV_START VHT80 st=%u -> fallback HT20\r\n", gWifi.vdevStartStatus);
                gWifi.connVht80 = false;
            }
        }
        if (!started) {
            gWifi.connHe = false;
            gWifi.connHe160 = false;
            gWifi.connVht80 = false;
            gWifi.connBwMhz = 20u;
            if (!tryVdevStart(is5g ? 4u : 5u, 0u, 0u)) {
                sm8845_usbcon_printf("[wifi] JOIN: VDEV_START HT20 failed (got=%u st=%u)\r\n",
                                     gWifi.gotVdevStartResp ? 1u : 0u, gWifi.vdevStartStatus);
                failStage = OPD_JSTG_VDEV_START;
                failStatus = static_cast<uint16_t>(gWifi.gotVdevStartResp ? gWifi.vdevStartStatus : 0xfffeu);
                failRes = gWifi.gotVdevStartResp ? OPD_WIFI_RES_FAIL : OPD_WIFI_RES_TIMEOUT;
                goto fail_join;
            }
        }
        gWifi.vdevStarted = true;
        wifiSetupPeerReoQueues();
    }

    // Step 3: 802.11 Authentication (WPA3-SAE Dragonfly with transition fallback to Open Auth + WPA2-PSK)
    gWifi.staState = OPD_STA_AUTH;
    if (gWifi.connAkm == opd2515_wpa2::kRsnAkmSae) {
        bool saeOk = wifiRunSaeAuth(req, gWifi.connH2e);
        if (!saeOk && gWifi.connH2e) {
            sm8845_usbcon_printf("[wifi] JOIN: SAE H2E failed -> retrying SAE Hunting-and-Pecking\r\n");
            gWifi.connH2e = false;
            saeOk = wifiRunSaeAuth(req, false);
        }
        if (saeOk) {
            (void)wifiInitWpaKeySession(req, gWifi.sae.pmk);
        } else if (gWifi.connHasAkmPsk) {
            sm8845_usbcon_printf("[wifi] JOIN: SAE failed on transition AP -> falling back to Open Auth + WPA2-PSK\r\n");
            gWifi.connAkm = opd2515_wpa2::kRsnAkmPsk;
            gWifi.connPmf = false;
            gWifi.connH2e = false;
            gWifi.connRsnCap = 0xffffu;
            if (!wifiInitWpaKeySession(req, nullptr)) {
                failStage = OPD_JSTG_PMK; failStatus = 1u; failRes = OPD_WIFI_RES_BAD_KEY;
                goto fail_join;
            }
        } else {
            sm8845_usbcon_printf("[wifi] JOIN: WPA3-SAE authentication failed\r\n");
            failStage = OPD_JSTG_SAE; failStatus = gWifi.saeRxState; failRes = OPD_WIFI_RES_FAIL;
            goto fail_join;
        }
    }
    if (gWifi.connAkm != opd2515_wpa2::kRsnAkmSae) {
        gWifi.gotAuthResp = false;
        gWifi.authRespStatus = 0xffffu;
        for (unsigned attempt = 0; attempt < 3u && !gWifi.gotAuthResp; ++attempt) {
            uint32_t flen = buildAuthReqFrame(gWifi.mgmtFrameBuf, sizeof(gWifi.mgmtFrameBuf),
                                              gWifi.macAddr, gWifi.connBssid, gWifi.mgmtSeqNum++);
            (void)wifiSendMgmtFrame(gWifi.mgmtFrameBuf, flen, 0u);
            for (uint32_t ms = 0; ms < 500u && !gWifi.gotAuthResp; ms += 2u) {
                wmiDrainEvents(16u, false);
                IOSleep(2);
            }
        }
        if (!gWifi.gotAuthResp || gWifi.authRespStatus != 0u) {
            sm8845_usbcon_printf("[wifi] JOIN: Auth failed (got=%u status=%u)\r\n",
                                 gWifi.gotAuthResp ? 1u : 0u, gWifi.authRespStatus);
            failStage = OPD_JSTG_AUTH;
            failStatus = gWifi.gotAuthResp ? gWifi.authRespStatus : 0xfffeu;
            failRes = gWifi.gotAuthResp ? OPD_WIFI_RES_FAIL : OPD_WIFI_RES_TIMEOUT;
            goto fail_join;
        }
    }

    // Step 4: 802.11 Assoc Request (up to 3 attempts; chanfreq=0 uses VDEV home channel)
    gWifi.staState = OPD_STA_ASSOC;
    gWifi.groupWatch.leave();
    gWifi.gotAssocResp = false;
    gWifi.assocRespStatus = 0xffffu;
    gWifi.assocRespAid = 0u;
    for (unsigned attempt = 0; attempt < 3u && !gWifi.gotAssocResp; ++attempt) {
        uint32_t flen = buildAssocReqFrame(
            gWifi.mgmtFrameBuf, sizeof(gWifi.mgmtFrameBuf),
            gWifi.macAddr, gWifi.connBssid, gWifi.connSsid, gWifi.connSsidLen,
            is5g, gWifi.connWpa2, gWifi.mgmtSeqNum++, gWifi.connGroupCipher, gWifi.connVht80,
            gWifi.connAkm, gWifi.connPmf, gWifi.connH2e, gWifi.connHe, gWifi.connHe160,
            gWifi.connHasAppleIe, 0x02u, gWifi.connRsnCap, gWifi.connOnly20);
        (void)wifiSendMgmtFrame(gWifi.mgmtFrameBuf, flen, 0u);
        for (uint32_t ms = 0; ms < 600u && !gWifi.gotAssocResp; ms += 2u) {
            wmiDrainEvents(16u, false);
            IOSleep(2);
        }
    }
    if (!gWifi.gotAssocResp || gWifi.assocRespStatus != 0u) {
        sm8845_usbcon_printf("[wifi] JOIN: Assoc failed (got=%u status=%u)\r\n",
                             gWifi.gotAssocResp ? 1u : 0u, gWifi.assocRespStatus);
        failStage = OPD_JSTG_ASSOC;
        failStatus = gWifi.gotAssocResp ? gWifi.assocRespStatus : 0xfffeu;
        failRes = gWifi.gotAssocResp ? OPD_WIFI_RES_FAIL : OPD_WIFI_RES_TIMEOUT;
        goto fail_join;
    }
    gWifi.connAid = gWifi.assocRespAid ? gWifi.assocRespAid : 1u;

    // Step 5: WMI_PEER_ASSOC (0x6005) -> wait WMI_PEER_ASSOC_CONF (0x6006) -> WMI_VDEV_UP (0x5005)
    //         (Stock trace never sends DROP_UNENCRY=1 before 4-way; relies on NEED_PTK_4WAY|NEED_GTK_2WAY)
    {
        if (gWifi.connPmf) {
            uint32_t plen = buildWmiPdevSetParamCmd(gWifi.wmiTlvBuf, gWifi.vdevPdevId, kWmiPdevParamPmfQos, 1u);
            (void)wmiSendCmd(kWmiCmdPdevSetParam, gWifi.wmiTlvBuf, plen);
        }
        const uint32_t peerAkm = (gWifi.connAkm == opd2515_wpa2::kRsnAkmSae) ? kWmiAuthWpa3Sae :
                                 ((gWifi.connAkm == opd2515_wpa2::kRsnAkmPskSha256) ? kWmiAuthWpa2PskSha256 :
                                  (gWifi.connAkm == opd2515_wpa2::kRsnAkmEap) ? kWmiAuthWpa2Eap : kWmiAuthWpa2Psk);
        gWifi.gotPeerAssocConf = false;
        gWifi.peerAssocStatus = 0xffu;
        uint32_t palen = buildWmiPeerAssocCmd(
            gWifi.wmiTlvBuf, sizeof(gWifi.wmiTlvBuf), 0u, gWifi.connBssid,
            gWifi.connAid, gWifi.connCaps, is5g, gWifi.connWpa2, gWifi.connHt,
            gWifi.connVht80, gWifi.connPmf, gWifi.connHe, gWifi.connHe160, gWifi.connHeOps,
            gWifi.connHasHeCap ? &gWifi.connHeCap : nullptr, peerAkm, gWifi.connOnly20);
        if (!palen || !wmiSendCmd(kWmiCmdPeerAssoc, gWifi.wmiTlvBuf, palen)) {
            failStage = OPD_JSTG_PEER_ASSOC; failStatus = 0xfffdu; failRes = OPD_WIFI_RES_FAIL;
            goto fail_join;
        }
        for (uint32_t ms = 0; ms < 500u && !gWifi.gotPeerAssocConf; ms += 2u) {
            wmiDrainEvents(8u, false);
            IOSleep(2);
        }
        if (!gWifi.gotPeerAssocConf || gWifi.peerAssocStatus != 0u) {
            sm8845_usbcon_printf("[wifi] JOIN: PEER_ASSOC failed (got=%u st=%u)\r\n",
                                 gWifi.gotPeerAssocConf ? 1u : 0u, gWifi.peerAssocStatus);
            failStage = OPD_JSTG_PEER_ASSOC;
            failStatus = static_cast<uint16_t>(gWifi.gotPeerAssocConf ? gWifi.peerAssocStatus : 0xfffeu);
            failRes = gWifi.gotPeerAssocConf ? OPD_WIFI_RES_FAIL : OPD_WIFI_RES_TIMEOUT;
            goto fail_join;
        }
    }
    {
        uint8_t ubuf[0x28u];
        buildWmiVdevUpCmd(ubuf, 0u, gWifi.connAid, gWifi.connBssid);
        if (!wmiSendCmd(kWmiCmdVdevUp, ubuf, sizeof(ubuf))) {
            failStage = OPD_JSTG_VDEV_UP; failStatus = 0xfffdu; failRes = OPD_WIFI_RES_FAIL;
            goto fail_join;
        }
        gWifi.vdevUp = true;
        if (gWifi.connWpa2) {
            const uint32_t rsnCapVal = (gWifi.connRsnCap != 0xffffu) ? gWifi.connRsnCap : 0x000cu;
            uint32_t rlen = buildWmiVdevSetParamCmd(gWifi.wmiTlvBuf, 0u, kVdevParamRsnCap, rsnCapVal);
            (void)wmiSendCmd(kWmiCmdVdevSetParam, gWifi.wmiTlvBuf, rlen);
        }
    }

    if (!gWifi.connWpa2) {
        uint8_t pbuf[0x18u];
        buildWmiPeerSetParamCmd(pbuf, 0u, gWifi.connBssid, kPeerParamAuthorize, 1u);
        (void)wmiSendCmd(kWmiCmdPeerSetParam, pbuf, sizeof(pbuf));
        gWifi.staState = OPD_STA_UP;
        gWifi.only20Unproven = false;
        gWifi.lastConnResult = OPD_WIFI_RES_OK;
        wifiApplyPostConnectParams();
        opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_OK, 0u, gWifi.connFreqMhz, gWifi.connAkm,
                           0u, 0u, gWifi.connSsid, gWifi.connSsidLen);
        __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[wifi] JOIN OPEN COMPLETE! Link UP (AID=%u)\r\n", gWifi.connAid);
        if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_OK);
    } else if (gWifi.connEnterprise) {
        // L2 association is accepted. airportd/eapolclient now runs EAP/PEAP;
        // the MSK will arm the software RSN 4-way engine. Do not post link-up yet.
        gWifi.staState = OPD_STA_KEYS;
        gWifi.stateDeadlineMs = wifiNowMs() + 180000ULL;
        sm8845_usbcon_printf("[wifi] ENTERPRISE Assoc OK (AID=%u), waiting for EAP + MSK...\r\n", gWifi.connAid);
        if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_ASSOC_ACCEPTED);
    } else {
        gWifi.staState = OPD_STA_KEYS;
        gWifi.stateDeadlineMs = wifiNowMs() + 8000ULL;
        sm8845_usbcon_printf("[wifi] Assoc OK (AID=%u), waiting for WPA2 EAPOL 4-way handshake on DP...\r\n",
                             gWifi.connAid);
    }
    return;

fail_join:
    opd_wifi_diag_push(&gWifi.diagRing, failStage ? failStage : OPD_JSTG_INIT, failStatus,
                       gWifi.connFreqMhz, gWifi.connAkm,
                       static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                       gWifi.connSsidLen ? gWifi.connSsid : req.ssid,
                       gWifi.connSsidLen ? gWifi.connSsidLen : req.ssidLen);
    wifiDoDisconnect();
    gWifi.lastConnResult = failRes;
    __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
    if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(failRes);
}

// Only the Wi-Fi worker may restart WPSS. No locks are held across callbacks
// or the firmware boot sequence, which can sleep for several seconds.
__attribute__((noinline))
void recoverWifi() {
    const uint32_t epoch = opd2515_wifi_net_begin_recovery();
    const int isFatal = opd2515_wpss_is_fatal();
    opd_wifi_fault_note(WF_RESET, ringFaulted(), opd2515_wifi_teardown_pending());
    sm8845_usbcon_printf("[wifi] WPSS fault: fatal=%d invalid_ring=%u; dumping SMEM and stopping data path\r\n",
                         isFatal, ringFaulted() ? 1u : 0u);
    // Capture SMEM 611/626 crash reason BEFORE opd2515_wpss_restart() overwrites it.
    opd2515_wpss_dump_crash_reason();

    IOLockLock(gWifi.lock);
    const bool scanning = gWifi.scanActive || gWifi.pendScan.pending;
    const bool joining = gWifi.pendConn.pending || gWifi.staState == OPD_STA_KEYS;
    const uint32_t gen = gWifi.pendConn.pending ? gWifi.pendConn.gen : gWifi.activeConnGen;
    const bool wasConnected = gWifi.staState == OPD_STA_UP;
    // Keep the normal configure slot writable throughout SSR so a later stop wins. A chip that does not wake from system
    // sleep comes here with AWDL already stopped by wifiWowEnter().
    gWifi.pendAwdlCfg = opdWifiResumeAwdl(gWifi.awdlVdevUp || gWifi.awdlEnabled || gWifiWowAwdl, gWifi.pendAwdlCfg,
                                         gWifi.pendAwdlCfgEn, gWifi.pendAwdlCfgMode,
                                         gWifi.pendAwdlCfgHasMac);
    gWifiWowAwdl = false;
    gWifi.numAps = 0u;
    gWifi.scanRefresh.cancel();
    IOLockUnlock(gWifi.lock);

    // Drain any sender that passed the readiness check before the fault.
    IOLockLock(gWifi.txLock);
    gWifi.dpReady = false;
    IOLockUnlock(gWifi.txLock);
    opd2515_wifi_reset_state();
    if (joining) {
        gWifi.lastConnResult = OPD_WIFI_RES_FAIL;
        __atomic_store_n(&gWifi.doneConnGen, gen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
    }
    if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(1);
    if (scanning) {
        __atomic_fetch_add(&gWifi.scanDoneSeq, 1u, __ATOMIC_RELEASE);
        if (gWifi.cb.onScanDone) gWifi.cb.onScanDone(false);
    }

    const bool ready = opdWifiRetry([](unsigned attempt) {
        opd2515_wifi_invalidate_mission();
        opd_wifi_fault_note(WF_RESTART, attempt + 1u);
        IOSleep(500u << attempt);
        const bool mission = opd2515_wpss_restart() == 0 && opd2515_wifi_ensure_mission();
        if (mission && wifiRunWmiInitAndVdev() &&
            opdWifiReady(mission, gWifi.wmiReady, gWifi.httVerOk, gWifi.dpReady, gWifi.vdevCreated,
                         ringFaulted(), opd2515_wpss_is_fatal())) return true;
        opd2515_wifi_reset_state();
        return false;
    });
    gWifi.autoInitDone = ready;
    sm8845_usbcon_printf("[wifi] WPSS recovery: %s\r\n", gWifi.autoInitDone ? "ready" : "offline");
    opd2515_wifi_net_end_recovery(epoch, ready, wasConnected);
    opd2515_wifi_release_recovery();
}

// ---- Main Wi-Fi background worker thread ----
// Worker thread: what the firmware answers for the sleeping host. Without the first, other machines lose this one's address
// within seconds and a magic packet cannot reach it. Without the second, the AP drops the connection at its next group rekey.
__attribute__((noinline))
void wifiWowOffload(bool on) {
    static uint8_t buf[kArpNsOffloadMax];
    static WifiOffloadAddrs addrs;
    if (gWifiWowCfg & kWowMagic) {
        addrs = {};
        if (on) {
            addrs.v4Count = opd2515_wifi_net_addresses(false, addrs.v4[0], 4u, kOffloadV4Max);
            addrs.v6Count = opd2515_wifi_net_addresses(true, addrs.v6[0], 16u, kOffloadV6Max);
        }
        (void)wmiSendCmd(kWmiCmdArpNsOffload, buf, buildWmiArpNsOffloadCmd(buf, 0u, on ? &addrs : nullptr, gWifi.macAddr));
    }
    if (gWifi.vdevUp && gWifi.wpa2.handshakeDone) {
        (void)wmiSendCmd(kWmiCmdGtkOffload, buf, buildWmiGtkOffloadCmd(buf, 0u, on, gWifi.wpa2.ptk, gWifi.wpa2.replayCtr));
        memset(buf, 0, sizeof(buf));
    }
}

// Pipe 2 carries WMI_WOW_WAKEUP_HOST. Its status ring raises an interrupt for every entry: the chip writes the GIC
// interrupt number (MSI data) to the doorbell behind kMsiIovaAddr. As in linux ath11k_hal_srng_dst_hw_init, the write needs the enable
// bit in the upper address word; PRODUCER_INT_SETUP holds the batch threshold in words.
constexpr uint32_t kMsiEnable = 1u << 8;
void wifiCe2Irq(bool on) {
    const uint32_t r0 = gWifi.ce2.status.r0;
    barWr32(gWifi.barVa, r0 + 0x50u, on ? opd2515_lpm::kIntidWifiCe2 : 0u);
    barWr32(gWifi.barVa, r0 + 0x4cu, on ? kMsiEnable : 0u);
    barWr32(gWifi.barVa, r0 + 0x24u, on ? gWifi.ce2.status.esz : 0u);
}

__attribute__((noinline))
void wifiWowDrain(uint32_t ms) {
    for (uint32_t t = 0u; t < ms; t += 4u) {
        wmiDrainEvents(16u, false);
        (void)wifiPollDp();
        IOSleep(4);
    }
}

// Worker thread: every message until one arrives, which ends the refusals of a firmware with a silent log. The usual level comes
// back before the firmware is suspended: a log message arrives on the pipe whose interrupt ends the system's sleep. Returns
// false when it did not come back; then the firmware must not be suspended, and the worker thread sets the level later.
__attribute__((noinline))
bool wifiWowOpenLog() {
    gWifiWowLog = true;
    const uint32_t seen = gWifi.wmiDiagEvtCount + gWifi.ce7RxCount;
    const uint64_t startMs = wifiNowMs();
    (void)wifiSetDbglogEnable(true);
    while (gWifi.wmiDiagEvtCount + gWifi.ce7RxCount == seen && wifiNowMs() - startMs < kWowLogMs) wifiWowDrain(8u);
    gWifiWowLogMs = static_cast<uint32_t>(wifiNowMs() - startMs);
    if (wifiSetDbglogEnable(false) || wifiSetDbglogEnable(false)) return true;
    __atomic_store_n(&gWifi.pendDbglogOff, true, __ATOMIC_RELEASE);
    return false;
}

// Worker thread: what the driver knows about a firmware that did not suspend.
__attribute__((noinline))
void wifiWowReport(int32_t rc, uint32_t ms, uint32_t diag0, uint32_t ce70) {
    uint32_t tx = 0u;
    IOLockLock(gWifi.txLock);
    for (const bool b : gWifi.txSlots.busy) tx += b ? 1u : 0u;
    IOLockUnlock(gWifi.txLock);
    sm8845_usbcon_printf("[wifi] wow not entered: rc=%d tries=%u in %ums ack=%08x retry=%u log=%u/%ums sta=%u scan=%u awdl=%u/%u tx=%u"
                         " credits=%u stalls=%u events=%u/%u fatal=%u\r\n", rc, gWifiWowTries, ms, gWifiWowRaw,
                         gWifiWowRetry ? 1u : 0u, gWifiWowLog ? 1u : 0u, gWifiWowLogMs, gWifi.staState, gWifi.scanActive ? 1u : 0u,
                         gWifi.awdlVdevCreated ? 1u : 0u, gWifi.awdlVdevUp ? 1u : 0u, tx, gWifi.wmiTxCredits,
                         gWifi.wmiCreditStallCnt, gWifi.wmiUnknownEvtCount - diag0, gWifi.ce7RxCount - ce70,
                         opd2515_wpss_is_fatal() ? 1u : 0u);
}

// Worker thread: asks until the firmware agrees or `l` ends.
__attribute__((noinline))
int32_t wifiWowAsk(const WowLimits &l, uint64_t startMs) {
    uint8_t buf[0x10u];
    const uint32_t len = buildWmiWowEnableCmd(buf, (gWifiWowCfg & kWowNoPause) ? 1u : 0u, sleepWowFlags(gWifiWowFlags, gWifiWowDtim));
    // A log that is on already, by `s6 wifi diag on`, stays as it is.
    const bool logOn = __atomic_load_n(&gWifi.dbglogEnabled, __ATOMIC_ACQUIRE);
    for (;;) {
        gWifiWowAck = 0u;
        gWifiWowRaw = 0u;
        ++gWifiWowTries;
        if (!wmiSendCmd(kWmiCmdWowEnable, buf, len)) return -5;
        for (uint32_t ms = 0u; ms < kWowAnswerMs && gWifiWowAck == 0u; ms += 2u) {
            wmiDrainEvents(16u, false);
            (void)wifiPollDp();
            if (gWifiWowAck == 0u) IOSleep(2);
        }
        if (gWifiWowAck == kHtcMsgSuspendComplete) return 0;
        if (gWifiWowAck == 0u) return -60;
        const WowNext next = wowRefused(l, gWifiWowTries, static_cast<uint32_t>(wifiNowMs() - startMs), logOn || gWifiWowLog);
        if (next == WowNext::Stop) return -16;
        if (next == WowNext::OpenLog && !wifiWowOpenLog()) return -5;
        wifiWowDrain(kWowPauseMs);
    }
}

// Worker thread, before the firmware is suspended with awdl0 stopped: en0 sleeps with the width it was associated with.
__attribute__((noinline))
void wifiNarrowForSleep() {
    auto &n = gWifi.awdlNarrow;
    n.transfer = false; // awdl0 comes back without one
    if (!n.narrow || gWifi.staState != OPD_STA_UP) return;
    opd2515_awdl::AwdlNarrow::In in;
    in.nowMs = wifiNowMs();
    n.sent(gWifi.connBwMhz, wmiSetVdevParam(kVdevParamWidthNotify, chWidthCode(gWifi.connBwMhz)), in);
}

// Worker thread: asks the firmware to suspend and waits until it stopped using the host.
__attribute__((noinline))
int32_t wifiWowEnter() {
    gWifiWowAwdl = gWifi.awdlEnabled && !(gWifiWowCfg & kWowKeepAwdl);
    if (gWifiWowAwdl || (gWifi.awdlVdevCreated && !(gWifiWowCfg & kWowKeepAwdl))) wifiAwdlDoStop();
    wifiNarrowForSleep();
    uint8_t buf[0x10u];
    if (gWifiWowCfg & kWowWakeEvents) {
        (void)wmiSendCmd(kWmiCmdWowWakeEvents, buf, buildWmiWowWakeEventsCmd(buf, 0u, true,
                         kWowStaWakeEvents | ((gWifiWowCfg & kWowMagic) ? kWowMagicEvent : 0u)));
    }
    if ((gWifiWowCfg & kWowDataFilter) && !(gWifiWowCfg & kWowMagic)) {
        (void)wmiSendCmd(kWmiCmdHwDataFilter, buf, buildWmiHwDataFilterCmd(buf, 0u, true, kFilterBroadcast));
    }
    wifiWowOffload(true);
    const uint32_t dtim = sleepDtim(__atomic_load_n(&opd2515_wifi_sleep_dtim, __ATOMIC_ACQUIRE), (gWifiWowCfg & kWowMagic) != 0u);
    if (dtim > 1u || gWifiWowDtim > 1u) {
        const bool ok = wmiSetVdevParam(kVdevParamMaxLiModDtim, kSleepBeaconsMax) && wmiSetVdevParam(kVdevParamModulatedDtim, dtim > 1u ? dtim : 1u);
        gWifiWowDtim = ok ? dtim : 0u;
    }
    // Without WMI_PDEV_PARAM_IDLE_PS_CONFIG the firmware accepts the suspend but WPSS never enters its sleep state.
    if (gWifiWowCfg & kWowIdlePs) {
        (void)wmiSendCmd(kWmiCmdPdevSetParam, buf, buildWmiPdevSetParamCmd(buf, gWifi.vdevPdevId, kWmiPdevParamIdlePs, 1u));
    }
    const uint32_t diag0 = gWifi.wmiUnknownEvtCount, ce70 = gWifi.ce7RxCount;
    const uint64_t startMs = wifiNowMs();
    gWifiWowTries = 0u;
    gWifiWowLog = false;
    gWifiWowLogMs = 0u;
    const int32_t rc = wifiWowAsk(gWifiWowRetry ? kWowAgain : kWowFirst, startMs);
    const uint32_t ms = static_cast<uint32_t>(wifiNowMs() - startMs);
    if (rc != 0) {
        wifiWowReport(rc, ms, diag0, ce70);
        return rc;
    }
    if (gWifiWowCfg & kWowMagic) wifiCe2Irq(true);
    if (gWifiWowRetry || gWifiWowTries > 1u) {
        sm8845_usbcon_printf("[wifi] wow entered: tries=%u in %ums retry=%u log=%u/%ums\r\n", gWifiWowTries, ms,
                             gWifiWowRetry ? 1u : 0u, gWifiWowLog ? 1u : 0u, gWifiWowLogMs);
    }
    return 0;
}

// Worker thread: tells the firmware that the host is back and waits for its answer.
__attribute__((noinline))
void wifiWowLeave() {
    uint8_t buf[0x10u];
    const uint32_t seen = gWifiWowUp;
    if (gWifiWowCfg & kWowMagic) wifiCe2Irq(false);
    const uint32_t len = buildWmiWowHostWakeupCmd(buf, false);
    const bool sent = wmiSendCmd(kWmiCmdWowHostWakeup, buf, len);
    uint32_t ms = 0u;
    for (; sent && gWifiWowRc == 0 && ms < 3000u && gWifiWowUp == seen; ms += 2u) {
        wmiDrainEvents(16u, false);
        (void)wifiPollDp();
        if (gWifiWowUp == seen) IOSleep(2);
    }
    sm8845_usbcon_printf("[wifi] wow leave: sent=%u answered=%u after %ums\r\n", sent ? 1u : 0u,
                         gWifiWowUp != seen ? 1u : 0u, ms);
    if (gWifiWowCfg & kWowIdlePs) {
        (void)wmiSendCmd(kWmiCmdPdevSetParam, buf, buildWmiPdevSetParamCmd(buf, gWifi.vdevPdevId, kWmiPdevParamIdlePs, 0u));
    }
    wifiWowOffload(false);
    if ((gWifiWowCfg & kWowMagic) && (gWifiWowCfg & kWowWakeEvents)) { // the setting may be off at the next sleep
        (void)wmiSendCmd(kWmiCmdWowWakeEvents, buf, buildWmiWowWakeEventsCmd(buf, 0u, false, kWowMagicEvent));
    }
    if (gWifiWowCfg & kWowDataFilter) {
        (void)wmiSendCmd(kWmiCmdHwDataFilter, buf, buildWmiHwDataFilterCmd(buf, 0u, false, kFilterBroadcast));
    }
    if (gWifiWowAwdl) (void)wifiAwdlDoStart(0u);
    gWifiWowAwdl = false;
}

// Worker thread, for a sleep without a link: suspends the firmware with WMI_PDEV_SUSPEND and asks again while it refuses,
// within the limits of WoW.
__attribute__((noinline))
int32_t wifiSuspendEnter() {
    gWifiWowAwdl = gWifi.awdlEnabled && !(gWifiWowCfg & kWowKeepAwdl);
    if (gWifiWowAwdl || (gWifi.awdlVdevCreated && !(gWifiWowCfg & kWowKeepAwdl))) wifiAwdlDoStop();
    uint8_t buf[0x10u];
    if (gWifiWowCfg & kWowIdlePs) {
        (void)wmiSendCmd(kWmiCmdPdevSetParam, buf, buildWmiPdevSetParamCmd(buf, gWifi.vdevPdevId, kWmiPdevParamIdlePs, 1u));
    }
    const WowLimits &l = gWifiWowRetry ? kWowAgain : kWowFirst;
    const uint64_t startMs = wifiNowMs();
    const uint32_t len = buildWmiPdevSuspendCmd(buf, gWifi.vdevPdevId);
    gWifiWowTries = 0u;
    gWifiSuspendSent = false;
    int32_t rc = -60;
    for (;;) {
        gWifiWowAck = 0u;
        gWifiWowRaw = 0u;
        ++gWifiWowTries;
        if (!wmiSendCmd(kWmiCmdPdevSuspend, buf, len)) { rc = -5; break; }
        gWifiSuspendSent = true;
        for (uint32_t ms = 0u; ms < kWowAnswerMs && gWifiWowAck == 0u; ms += 2u) {
            wmiDrainEvents(16u, false);
            if (gWifiWowAck == 0u) IOSleep(2);
        }
        if (gWifiWowAck == kHtcMsgSuspendComplete) { rc = 0; break; }
        if (gWifiWowAck == 0u) { rc = -60; break; }
        rc = -16;
        if (gWifiWowTries >= l.tries || wifiNowMs() - startMs >= l.budgetMs) break;
        wifiWowDrain(kWowPauseMs);
    }
    sm8845_usbcon_printf("[wifi] suspend without a link: rc=%d tries=%u in %ums ack=%08x sta=%u awdl=%u\r\n", rc, gWifiWowTries,
                         static_cast<uint32_t>(wifiNowMs() - startMs), gWifiWowRaw, gWifi.staState, gWifiWowAwdl ? 1u : 0u);
    return rc;
}

// Worker thread: resumes the firmware suspended by wifiSuspendEnter() and waits for its answer.
__attribute__((noinline))
void wifiSuspendLeave() {
    uint8_t buf[0x10u];
    const uint32_t seen = gWifiResumeUp;
    const bool sent = gWifiSuspendSent && wmiSendCmd(kWmiCmdPdevResume, buf, buildWmiPdevResumeCmd(buf, gWifi.vdevPdevId));
    gWifiSuspendSent = false;
    uint32_t ms = 0u;
    for (; sent && ms < 1000u && gWifiResumeUp == seen; ms += 2u) {
        wmiDrainEvents(16u, false);
        if (gWifiResumeUp == seen) IOSleep(2);
    }
    if (gWifiWowCfg & kWowIdlePs) {
        (void)wmiSendCmd(kWmiCmdPdevSetParam, buf, buildWmiPdevSetParamCmd(buf, gWifi.vdevPdevId, kWmiPdevParamIdlePs, 0u));
    }
    sm8845_usbcon_printf("[wifi] resume without a link: sent=%u answered=%u after %ums\r\n", sent ? 1u : 0u,
                         gWifiResumeUp != seen ? 1u : 0u, ms);
    if (gWifiWowAwdl) (void)wifiAwdlDoStart(0u);
    gWifiWowAwdl = false;
}

int32_t wifiSleepEnter() {
    return gWifiSleepPath == static_cast<uint32_t>(ChipSleepPath::kSuspend) ? wifiSuspendEnter() : wifiWowEnter();
}

void wifiSleepLeave() {
    if (gWifiSleepPath == static_cast<uint32_t>(ChipSleepPath::kSuspend)) wifiSuspendLeave();
    else wifiWowLeave();
}

// Worker thread, after the events and frames that came in were read: asks the AP whether it is still there, and ends the
// connection when it does not answer.
__attribute__((noinline))
void wifiLinkCheckTick(uint64_t nowMs) {
    LinkCheck &c = gWifi.linkCheck;
    if (const uint32_t test = __atomic_exchange_n(&gWifi.pendLinkTest, 0u, __ATOMIC_ACQ_REL)) {
        c.stop();
        c.start(nowMs);
        gWifi.linkTestGone = test == 2u;
    }
    if (!c.active) {
        gWifi.linkTestGone = false;
        return;
    }
    if (gWifi.staState != OPD_STA_UP) return c.stop();
    const bool gone = gWifi.linkTestGone;
    const LinkStep step = c.step(nowMs, opd2515_sys_asleep() || opd2515_lpm_is_sleeping() != 0, gWifi.scanActive);
    if (step == LinkStep::Probe) {
        const uint32_t len = buildProbeReqFrame(gWifi.mgmtFrameBuf, sizeof(gWifi.mgmtFrameBuf), gWifi.macAddr, gone ? kLinkTestNoAp : gWifi.connBssid,
                                                gWifi.connSsid, gWifi.connSsidLen, gWifi.connFreqMhz > 3000u, gWifi.mgmtSeqNum++);
        const uint32_t descId = gWifi.mgmtDescSeq & 0x7fffu;
        if (len && wifiSendMgmtFrame(gWifi.mgmtFrameBuf, len, 0u)) c.sent(descId);
    } else if (step == LinkStep::Lost) {
        sm8845_usbcon_printf("[wifi] AP does not answer %u probes after a beacon miss: disconnecting\r\n", kLinkProbes);
        __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
        if (gWifi.cb.onLinkLost) gWifi.cb.onLinkLost(static_cast<int>(kRoamReasonBeaconMiss));
    }
}

// Station frames that the hardware has not reported as finished. For diagnostics only and read without txLock: that lock is held
// for as long as the Wi-Fi chip sleeps, and wifi_diag is formatted under the lock of all the other diagnostics.
__attribute__((noinline))
uint32_t wifiStaTxPending() {
    return gWifi.txSlots.staBusy();
}

// Worker thread, after wifiLinkCheckTick(): logs when frames go out and nothing comes back, and with `saQueryOn` has the firmware
// ask an AP that disowns the station. The host cannot ask: it never sees the answers, see buildWmiPmfSetSaQueryCmd().
__attribute__((noinline))
void wifiQuietTick(uint64_t nowMs) {
    const StaTraffic &t = gWifi.staTraffic;
    if (__atomic_load_n(&gWifi.pendDisconnect, __ATOMIC_ACQUIRE)) return;
    const bool up = gWifi.staState == OPD_STA_UP;
    const bool asleep = opd2515_sys_asleep() || opd2515_lpm_is_sleeping() != 0;
    if (gWifi.quietWatch.step(nowMs, up, asleep, gWifi.scanActive, t)) {
        gWifi.quietCount++;
        sm8845_usbcon_printf("[wifi] en0 quiet: no unicast frame for %u ms while %u were sent, tx unfinished=%u rssi=%d awdl=%u (#%u)\r\n",
                             static_cast<uint32_t>(gWifi.quietWatch.quietMs), t.sent() - gWifi.quietWatch.from, wifiStaTxPending(),
                             static_cast<int>(gWifi.connRssiDbm), gWifi.awdlEnabled ? 1u : 0u, gWifi.quietCount);
    }
    if (!up || asleep || gWifi.saQuerySent || nowMs < gWifi.saQueryNextMs || !gWifi.connPmf || !gWifi.wpa2.hasIgtk ||
        !__atomic_load_n(&gWifi.saQueryOn, __ATOMIC_ACQUIRE)) return;
    uint8_t buf[0x10];
    const uint32_t len = buildWmiPmfSetSaQueryCmd(buf, 0u, kSaQueryRetryMs, kSaQueryRetries);
    gWifi.saQuerySent = wmiSendCmd(kWmiCmdPmfSetSaQuery, buf, len);
    gWifi.saQueryNextMs = gWifi.saQuerySent ? 0u : nowMs + kSaQueryResendMs;
    sm8845_usbcon_printf("[wifi] SA Query by the firmware -> %u\r\n", gWifi.saQuerySent ? 1u : 0u);
}

void wifiWorkerLoop(void *, wait_result_t) {
    wifiEnsureLocks();
    sm8845_usbcon_printf("[wifi] worker thread started: bringing up WCN7750 SNOC + DP + en0...\r\n");

    bool initOk = false;
    for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
        if (attempt > 0u) {
            gWifi.initRetries++;
            sm8845_usbcon_printf("[wifi] retrying WCN7750 bring-up (attempt %u/3, restarting WPSS)...\r\n",
                                 attempt + 1u);
            opd2515_wifi_invalidate_mission();
            opd2515_wifi_reset_state();
            (void)opd2515_wpss_restart();
            IOSleep(500);
        }
        if (opd2515_wifi_ensure_mission() && wifiRunWmiInitAndVdev()) {
            initOk = true;
            break;
        }
    }
    if (initOk) {
        gWifi.autoInitDone = true;
        for (uint32_t ms = 0u; ms < 5000u; ms += 100u) {
            opd2515_wifi_net_attach();
            if (opd2515_wifi_net_is_attached()) break;
            IOSleep(100);
        }
    } else {
        sm8845_usbcon_printf("[wifi] auto bring-up incomplete after 3 attempts; manual `s6 wifi` commands remain available\r\n");
    }

    unsigned busyBatches = 0;
    uint64_t nextRecovery = 0;
    for (;;) {
        const uint32_t park = __atomic_load_n(&gWifiPark, __ATOMIC_ACQUIRE);
        if (park == kWifiParkReq) {
            gWifiWowRc = ringFaulted() ? -5 : wifiSleepEnter();
            uint32_t want = kWifiParkReq;
            if (!__atomic_compare_exchange_n(&gWifiPark, &want, kWifiParked, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                wifiSleepLeave(); // the caller gave up waiting
                continue;
            }
        }
        if (park == kWifiResume) {
            __atomic_store_n(&gWifiPark, kWifiRun, __ATOMIC_RELEASE);
            if (!ringFaulted()) wifiSleepLeave();
        } else if (park != kWifiRun) {
            IOSleep(2);
            continue;
        }
        // Failed SSR clears ceReady. Explicit retries must still reach the worker.
        const bool retry = opd2515_wifi_net_retry_pending();
        if (!retry && !__atomic_load_n(&gWifi.ceReady, __ATOMIC_ACQUIRE)) {
            IOSleep(50);
            continue;
        }

        if (retry || ringFaulted() || opd2515_wpss_is_fatal()) {
            if ((!retry && wifiNowMs() < nextRecovery) || !opd2515_wifi_claim_recovery()) {
                IOSleep(100);
                continue;
            }
            recoverWifi();
            opd_wifi_fault_note(WF_RESULT, gWifi.autoInitDone);
            nextRecovery = wifiNowMs() + 5000u;
            continue;
        }

        // 1. Handle disconnect request
        if (__atomic_load_n(&gWifi.pendDisconnect, __ATOMIC_ACQUIRE)) {
            wifiDoDisconnect();
        }

        // 1b. Handle scan abort request
        if (__atomic_exchange_n(&gWifi.pendAbortScan, false, __ATOMIC_ACQ_REL)) {
            if (gWifi.scanActive) wifiStopActiveScan(400u);
        }

        // 2. Handle queued connect request
        bool hasConn = false;
        IOLockLock(gWifi.lock);
        if (gWifi.pendConn.pending) {
            gWifi.activeConnReq = gWifi.pendConn;
            gWifi.pendConn.pending = false;
            hasConn = true;
        }
        IOLockUnlock(gWifi.lock);
        if (hasConn) {
            wifiDoConnect(gWifi.activeConnReq);
        }
        if (ringFaulted()) continue;

        // 3. Handle queued scan request (never yank single-MAC off-channel during AUTH/ASSOC/KEYS!)
        bool hasScan = false;
        const bool joiningNow = (gWifi.staState >= OPD_STA_AUTH && gWifi.staState < OPD_STA_UP);
        IOLockLock(gWifi.lock);
        if (gWifi.pendScan.pending && !gWifi.scanActive && !joiningNow) {
            gWifi.activeScanReq = gWifi.pendScan;
            gWifi.pendScan.pending = false;
            hasScan = true;
        }
        IOLockUnlock(gWifi.lock);
        if (hasScan) {
            uint64_t scanNowMs = wifiNowMs();
            const bool targetedReq = !opd2515_a80211::scanIsBackgroundSweep(gWifi.activeScanReq.wildcard, gWifi.activeScanReq.numFreqs);
            if (gWifi.awdlEnabled && gWifi.staState == OPD_STA_UP && gWifi.numAps > 0u &&
                !targetedReq &&
                gWifi.awdlLastDataMs != 0u && scanNowMs >= gWifi.awdlLastDataMs &&
                (scanNowMs - gWifi.awdlLastDataMs) < 3000u) {
                // Active AWDL/AirDrop transfer: return cached AP list instead of yanking single-MAC off ch 149!
                opd_wifi_fault_note(WF_AWDL_DATA_GUARD, gWifi.activeScanReq.requestSeq);
                gWifi.awdlScanSkipped++;
                __atomic_fetch_add(&gWifi.scanDoneSeq, 1u, __ATOMIC_RELEASE);
                if (gWifi.cb.onScanDone) gWifi.cb.onScanDone(false);
            } else {
                bool started = wifiStartScanHwMulti(
                    gWifi.activeScanReq.numSsids ? gWifi.activeScanReq.ssids : nullptr,
                    gWifi.activeScanReq.numSsids ? gWifi.activeScanReq.ssidLens : nullptr,
                    gWifi.activeScanReq.numSsids,
                    gWifi.activeScanReq.wildcard,
                    gWifi.activeScanReq.numFreqs ? gWifi.activeScanReq.freqs : nullptr,
                    gWifi.activeScanReq.numFreqs,
                    gWifi.activeScanReq.passive, gWifi.activeScanReq.requestSeq);
                if (!started) {
                    // Always notify completion so gNet.scanning cannot wedge permanently at 1.
                    __atomic_fetch_add(&gWifi.scanDoneSeq, 1u, __ATOMIC_RELEASE);
                    if (gWifi.cb.onScanDone) gWifi.cb.onScanDone(false);
                }
            }
        }

        // 4. Drain WMI/HTT events & DP RX/TX
        uint32_t wmiBatch = wmiDrainEvents(16u, false);
        if (ringFaulted()) continue;
        uint32_t rxBatch = wifiPollDp();
        if (ringFaulted()) continue;
        if (__atomic_exchange_n(&gWifi.pendDbglogOff, false, __ATOMIC_ACQ_REL)) {
            (void)wifiSetDbglogEnable(false);
        }
        const uint8_t psOp = __atomic_exchange_n(&gWifi.pendStaPsOp, 0u, __ATOMIC_ACQ_REL);
        if (psOp != 0u) {
            const bool wantOn = (psOp == 2u);
            if (!wantOn || gWifi.staState == OPD_STA_UP) {
                (void)wifiSetStaPowersave(wantOn);
            }
        }

        // 5. Timeouts for active scan or WPA2 handshake + AWDL S1 worker tick
        uint64_t nowMs = wifiNowMs();
        wifiAwdlTickWorker(nowMs);
        wifiNarrowTick();
        wifiGroupKeyTick(nowMs);
        wifiGroupFrameTick(nowMs);
        wifiLinkCheckTick(nowMs);
        wifiQuietTick(nowMs);
        if (gWifi.scanActive && nowMs >= gWifi.scanDeadlineMs) {
            opd_wifi_fault_note(WF_TIMEOUT, gWifi.activeRequestSeq, gWifi.activeScanId);
            wifiStopActiveScan(200u);
        }
        if (gWifi.staState == OPD_STA_KEYS && nowMs >= gWifi.stateDeadlineMs) {
            sm8845_usbcon_printf("[wifi] WPA2 4-way handshake TIMEOUT (eapol rx=%u tx=%u)\r\n",
                                 gWifi.eapolRxCount, gWifi.eapolTxCount);
            opd_wifi_diag_push(&gWifi.diagRing, OPD_JSTG_EAPOL_TO,
                               static_cast<uint16_t>((gWifi.eapolRxCount << 8) | (gWifi.eapolTxCount & 0xffu)),
                               gWifi.connFreqMhz, gWifi.connAkm,
                               static_cast<uint8_t>(gWifi.eapolRxCount), static_cast<uint8_t>(gWifi.eapolTxCount),
                               gWifi.connSsid, gWifi.connSsidLen);
            wifiDumpDpRegs("wpa2-timeout");
            wifiDoDisconnect();
            gWifi.lastConnResult = OPD_WIFI_RES_TIMEOUT;
            __atomic_store_n(&gWifi.doneConnGen, gWifi.activeConnGen, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gWifi.connDoneSeq, 1u, __ATOMIC_RELEASE);
            if (gWifi.cb.onConnectDone) gWifi.cb.onConnectDone(OPD_WIFI_RES_TIMEOUT);
        }

        if ((rxBatch > 0u || wmiBatch > 0u) && ++busyBatches < 32u) continue;
        busyBatches = 0u;
        uint32_t sleepMs = 8u;
        if (gWifi.scanActive || gWifi.awdlEnabled ||
            (gWifi.staState >= OPD_STA_AUTH && gWifi.staState < OPD_STA_UP)) {
            sleepMs = 1u;
        } else if (gWifi.staState == OPD_STA_UP) {
            uint64_t idleMs = (gWifi.en0LastDataMs != 0u && nowMs >= gWifi.en0LastDataMs)
                            ? (nowMs - gWifi.en0LastDataMs) : 10000ULL;
            sleepMs = (idleMs < 100u) ? 1u : (idleMs < 1000u) ? 4u : 8u;
        }
        if (sleepMs == 8u) {
            const uint32_t gridMs = opd2515_quiet_delay_ms(1u);
            if (gridMs != 0u) sleepMs = gridMs;
        }
        IOSleep(sleepMs);
    }
}

__attribute__((noinline))
void wifiDumpEventStats() {
    sm8845_usbcon_printf("[wifi] RX stats: ce2=%u ep0=%u otherEp=%u short=%u bundle=%u scan=%u mgmt=%u unkWmi=%u\r\n",
                         gWifi.ce2.rxCount, gWifi.htcEp0RxCount, gWifi.htcOtherEpRxCount,
                         gWifi.htcShortRxCount, gWifi.htcBundleRxCount,
                         gWifi.scanEventCount, gWifi.mgmtRxCount, gWifi.wmiUnknownEvtCount);
    for (uint32_t i = 0; i < gWifi.numUnkEvts; ++i) {
        const auto &u = gWifi.unkEvts[i];
        sm8845_usbcon_printf("[wifi]   unk[%u] id=0x%08x cnt=%u len=%u w=%08x %08x %08x\r\n",
                             i, u.evtId, u.count, u.lastLen, u.w0, u.w1, u.w2);
    }
}

void wifiPrintScanTable() {
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    const uint32_t nAps = gWifi.aps ? gWifi.numAps : 0u;
    for (uint32_t i = 0; i + 1u < nAps; ++i) {
        uint32_t best = i;
        for (uint32_t j = i + 1u; j < nAps; ++j) {
            if (gWifi.aps[j].rssiDbm > gWifi.aps[best].rssiDbm) best = j;
        }
        if (best != i) {
            gWifi.sortTmpBss = gWifi.aps[i];
            gWifi.aps[i] = gWifi.aps[best];
            gWifi.aps[best] = gWifi.sortTmpBss;
        }
    }
    sm8845_usbcon_printf("\r\n[wifi] === WCN7750 Scan Table: %u APs (%u mgmt, drop=%u/%u/%u/%u, offCh=%u, %u scan evts) ===\r\n",
                         gWifi.numAps, gWifi.mgmtRxCount,
                         gWifi.mgmtDropShort, gWifi.mgmtDropCrc, gWifi.mgmtDropNoTlv, gWifi.mgmtDropOther,
                         gWifi.mgmtOffChanBleed,
                         gWifi.scanEventCount);
    wifiDumpEventStats();
    sm8845_usbcon_printf("[wifi]  #  RSSI   FREQ   CH  SEC         BSSID              SSID\r\n");
    for (uint32_t i = 0; i < nAps; ++i) {
        const Opd2515WifiBss &ap = gWifi.aps[i];
        const char *secStr = "OPEN";
        if (ap.secFlags & 8u)      secStr = "WPA3-SAE";
        else if (ap.secFlags & 4u) secStr = (ap.secFlags & 2u) ? "WPA/WPA2" : "WPA2";
        else if (ap.secFlags & 2u) secStr = "WPA";
        else if (ap.secFlags & 1u) secStr = "WEP/PRIV";
        sm8845_usbcon_printf("[wifi] %2u %4d  %4u  %3u  %-10s  %02x:%02x:%02x:%02x:%02x:%02x  %.*s\r\n",
                             i + 1u, static_cast<int>(ap.rssiDbm), ap.freqMhz, ap.channel, secStr,
                             ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
                             ap.ssidLen ? static_cast<int>(ap.ssidLen) : 8,
                             ap.ssidLen ? reinterpret_cast<const char *>(ap.ssid) : "<hidden>");
    }
    IOLockUnlock(gWifi.lock);
}

} // namespace

// ---- Public C API ----
extern "C" void opd2515_wifi_set_recovering(bool active) {
    __atomic_store_n(&gRecovering, active, __ATOMIC_RELEASE);
}

extern "C" void opd2515_wifi_autostart(void) {
    wifiEnsureLocks();
    if (__atomic_exchange_n(&gWifi.workerStarted, true, __ATOMIC_ACQ_REL)) return;
    thread_t th = nullptr;
    if (kernel_thread_start(wifiWorkerLoop, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gWifi.workerStarted, false, __ATOMIC_RELEASE);
    }
}

extern "C" void opd2515_wifi_set_callbacks(const struct Opd2515WifiNetCallbacks *cb) {
    if (cb) gWifi.cb = *cb;
}

extern "C" void opd2515_wifi_get_status(struct Opd2515WifiStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->state     = gWifi.staState;
    memcpy(out->bssid, gWifi.connBssid, 6u);
    memcpy(out->ssid, gWifi.connSsid, 32u);
    out->ssidLen   = gWifi.connSsidLen;
    out->freqMhz   = gWifi.connFreqMhz;
    out->rssiDbm   = gWifi.connRssiDbm;
    uint32_t rate100k = 0u;
    if (gWifi.staState == OPD_STA_UP) {
        if (gWifi.connHe160)      rate100k = 24019u;
        else if (gWifi.connHe && gWifi.connBwMhz >= 80u) rate100k = 12010u;
        else if (gWifi.connVht80) rate100k = 8667u;
        else if (gWifi.connHe)    rate100k = 2867u;
        else                      rate100k = 1444u;
    }
    out->txRate100k = rate100k;
    out->txPackets = gWifi.dpTxOk;
    out->rxPackets = gWifi.dpRxOk;
    out->inMission = gWifi.hw.inMission;
    out->dpReady   = gWifi.dpReady;
    out->eapolDone = gWifi.wpa2.handshakeDone;
    out->akmSuite  = gWifi.connAkm;
    out->pmfActive = gWifi.connPmf;
    out->phyMode   = gWifi.connHe ? 3u : (gWifi.connVht80 ? 2u : (gWifi.connHt ? 1u : 0u));
    out->bwMhz     = gWifi.connBwMhz;
}

extern "C" bool opd2515_wifi_get_country(char out[3]) {
    if (!out) return false;
    if (gWifi.lastRegCc.alpha2[0] >= 'A' && gWifi.lastRegCc.alpha2[0] <= 'Z' &&
        gWifi.lastRegCc.alpha2[1] >= 'A' && gWifi.lastRegCc.alpha2[1] <= 'Z') {
        out[0] = gWifi.lastRegCc.alpha2[0];
        out[1] = gWifi.lastRegCc.alpha2[1];
        out[2] = '\0';
        return true;
    }
    return false;
}

extern "C" int opd2515_wifi_bss_count(void) {
    return __atomic_load_n(&gWifi.aps, __ATOMIC_ACQUIRE) ? static_cast<int>(gWifi.numAps) : 0;
}

extern "C" void opd2515_wifi_get_err_stats(uint64_t *outTxDrop, uint64_t *outRxErr) {
    if (outTxDrop) *outTxDrop = gWifi.dpTxDrop;
    if (outRxErr)  *outRxErr  = gWifi.dpRxErr;
}

// See wifiQuietTick(). Can be set before the Wi-Fi chip is up.
extern "C" bool opd2515_wifi_get_auto_rejoin(void) { return __atomic_load_n(&gWifi.saQueryOn, __ATOMIC_ACQUIRE); }
extern "C" void opd2515_wifi_set_auto_rejoin(bool on) { __atomic_store_n(&gWifi.saQueryOn, on, __ATOMIC_RELEASE); }

extern "C" bool opd2515_wifi_bss_get(int idx, struct Opd2515WifiBss *out) {
    if (!out || idx < 0) return false;
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    bool ok = gWifi.aps && static_cast<uint32_t>(idx) < gWifi.numAps;
    if (ok) *out = gWifi.aps[idx];
    IOLockUnlock(gWifi.lock);
    return ok;
}

extern "C" int opd2515_wifi_req_scan_multi(const uint8_t (*ssids)[32], const uint8_t *ssidLens, uint32_t numSsids,
                                           bool wildcard, const uint32_t *freqs, uint32_t numFreqs, uint32_t requestSeq) {
    if (!gWifi.vdevCreated || recovering()) return ENETDOWN;
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    if (recovering() || !gWifi.vdevCreated || !gWifi.dpReady) {
        IOLockUnlock(gWifi.lock);
        return ENETDOWN;
    }
    memset(&gWifi.pendScan, 0, sizeof(gWifi.pendScan));
    uint32_t outN = 0u;
    if (ssids && ssidLens) {
        const uint32_t lim = numSsids < 10u ? numSsids : 10u;
        for (uint32_t i = 0; i < lim; ++i) {
            if (ssidLens[i] > 0u && ssidLens[i] <= 32u) {
                memcpy(gWifi.pendScan.ssids[outN], ssids[i], ssidLens[i]);
                gWifi.pendScan.ssidLens[outN] = ssidLens[i];
                outN++;
            }
        }
    }
    gWifi.pendScan.numSsids = static_cast<uint8_t>(outN);
    gWifi.pendScan.wildcard = wildcard || (outN == 0u);
    if (freqs && numFreqs > 0u) {
        if (numFreqs > 64u) numFreqs = 64u;
        memcpy(gWifi.pendScan.freqs, freqs, numFreqs * sizeof(uint32_t));
        gWifi.pendScan.numFreqs = numFreqs;
    }
    gWifi.pendScan.requestSeq = requestSeq;
    gWifi.pendScan.pending = true;
    IOLockUnlock(gWifi.lock);
    return 0;
}

extern "C" int opd2515_wifi_req_scan(const uint8_t *ssid, uint8_t ssidLen, const uint32_t *freqs, uint32_t numFreqs, uint32_t requestSeq) {
    uint8_t oneSsid[1][32] = {};
    uint8_t oneLen[1] = {};
    uint32_t n = 0u;
    if (ssid && ssidLen > 0u && ssidLen <= 32u) {
        memcpy(oneSsid[0], ssid, ssidLen);
        oneLen[0] = ssidLen;
        n = 1u;
    }
    return opd2515_wifi_req_scan_multi(n ? oneSsid : nullptr, n ? oneLen : nullptr, n, n == 0u, freqs, numFreqs, requestSeq);
}

extern "C" void opd2515_wifi_get_mac(uint8_t out[6]) {
    if (!out) return;
    memcpy(out, gWifi.macAddr, 6u);
}

extern "C" bool opd2515_wifi_scan_covers(const uint32_t *freqs, uint32_t count, uint64_t now, uint64_t maxAgeMs) {
    if (!gWifi.lock) return false;
    IOLockLock(gWifi.lock);
    const bool covered = gWifi.scanCoverage.covers(freqs, count, now, maxAgeMs);
    IOLockUnlock(gWifi.lock);
    return covered;
}

extern "C" void opd2515_wifi_forget_scan_coverage(void) {
    if (!gWifi.lock) return;
    IOLockLock(gWifi.lock);
    gWifi.scanCoverage.clear();
    gWifi.scanRefresh.cancel();
    IOLockUnlock(gWifi.lock);
}

extern "C" void opd2515_wifi_req_abort_scan(void) {
    opd2515_wifi_forget_scan_coverage();
    __atomic_store_n(&gWifi.pendAbortScan, true, __ATOMIC_RELEASE);
}

extern "C" int opd2515_wifi_req_connect_ex(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid,
                                           const char *pass, uint32_t passLen, bool isRawPmk) {
    if (recovering() || !gWifi.vdevCreated || !gWifi.dpReady) return ENETDOWN;
    if (!ssid || ssidLen == 0u || ssidLen > 32u || passLen > 64u) return EINVAL;
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    if (recovering() || !gWifi.vdevCreated || !gWifi.dpReady) {
        IOLockUnlock(gWifi.lock);
        return ENETDOWN;
    }
    uint32_t gen = ++gWifi.nextConnGen;
    if (gen == 0u) gen = ++gWifi.nextConnGen;
    memset(&gWifi.pendConn, 0, sizeof(gWifi.pendConn));
    gWifi.pendConn.gen = gen;
    memcpy(gWifi.pendConn.ssid, ssid, ssidLen);
    gWifi.pendConn.ssidLen = ssidLen;
    if (opd2515_a80211::hasJoinBssid(bssid)) {
        memcpy(gWifi.pendConn.bssid, bssid, 6u);
        gWifi.pendConn.hasBssid = true;
    }
    if (pass && passLen > 0u) {
        memcpy(gWifi.pendConn.pass, pass, passLen);
        gWifi.pendConn.passLen = passLen;
    }
    gWifi.pendConn.isRawPmk = isRawPmk;
    gWifi.pendConn.pending = true;
    __atomic_store_n(&gWifi.queuedConnGen, gen, __ATOMIC_RELEASE);
    IOLockUnlock(gWifi.lock);
    return 0;
}

extern "C" bool opd2515_wifi_has_pending_connect(void) {
    if (!gWifi.lock) return false;
    IOLockLock(gWifi.lock);
    bool p = gWifi.pendConn.pending;
    IOLockUnlock(gWifi.lock);
    return p;
}

extern "C" uint32_t opd2515_wifi_get_queued_join_gen(void) {
    return __atomic_load_n(&gWifi.queuedConnGen, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t opd2515_wifi_get_done_join_gen(void) {
    return __atomic_load_n(&gWifi.doneConnGen, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_wifi_req_connect(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid,
                                        const char *pass, uint32_t passLen) {
    return opd2515_wifi_req_connect_ex(ssid, ssidLen, bssid, pass, passLen, false);
}

extern "C" void opd2515_wifi_req_disconnect(void) {
    __atomic_store_n(&gWifi.pendDisconnect, true, __ATOMIC_RELEASE);
}

extern "C" bool opd2515_wifi_teardown_pending(void) {
    return __atomic_load_n(&gWifi.pendDisconnect, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_wifi_tx_eth(const uint8_t *frame, uint32_t len) {
    return wifiTxEthFrame(frame, len, false);
}

extern "C" void opd2515_wifi_reset_state(void) {
    opd2515_wifi_forget_scan_coverage();
    __atomic_store_n(&gWifi.ceReady, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.autoInitDone, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gRingFault, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.pendDisconnect, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.pendAbortScan, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.diagAutoDisable, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.pendDbglogOff, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.dbglogEnabled, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.staPsEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifi.pendStaPsOp, 0u, __ATOMIC_RELEASE);
    gWifi.linkCheck.stop();
    gWifi.saQuerySent = false;
    gWifi.groupKeys.stop();
    gWifi.groupWatch.leave();
    gWifi.htcReady = false;
    gWifi.wmiSvcReady = false;
    gWifi.wmiReady = false;
    gWifi.chanListSent = false;
    gWifi.vdevCreated = false;
    gWifi.umacDpReady = false;
    gWifi.dpReady = false;
    gWifi.mgmtRxSrngReady = false;
    gWifi.httVerOk = false;
    gWifi.wmiEp = 0u;
    gWifi.httEp = 0u;
    gWifi.wmiTxCredits = 4u;
    gWifi.peerCreated = false;
    gWifi.vdevStarted = false;
    gWifi.vdevUp = false;
    gWifi.scanActive = false;
    gWifi.activeScanId = 0u;
    gWifi.gotPeerCreateConf = false;
    gWifi.gotPeerAssocConf = false;
    gWifi.gotPeerDeleteResp = false;
    gWifi.gotVdevStartResp = false;
    gWifi.gotVdevStopped = false;
    gWifi.gotAwdlVdevStartResp = false;
    gWifi.gotAwdlVdevStopped = false;
    gWifi.gotAwdlVdevDeleteResp = false;
    gWifi.gotAwdlPeerCreateConf = false;
    gWifi.awdlPeerCreateStatus = 0xffu;
    gWifi.gotAwdlPeerAssocConf = false;
    gWifi.awdlPeerAssocStatus = 0xffu;
    gWifi.gotAwdlPeerDeleteResp = false;
    gWifi.gotInstallKeyComp = false;
    gWifi.gotAuthResp = false;
    gWifi.gotAssocResp = false;
    gWifi.awdlEnabled = false;
    gWifi.awdlRestarts.failed = false;
    gWifi.awdlVdevCreated = false;
    gWifi.awdlBssPeerCreated = false;
    gWifi.awdlVdevStarted = false;
    gWifi.awdlVdevUp = false;
    wifiResetTxSlots();
    memset(gWifi.awdlOffSlotBusy, 0, sizeof(gWifi.awdlOffSlotBusy));
    memset(gWifi.awdlHwPeers, 0, sizeof(gWifi.awdlHwPeers));
    memset(gWifi.httPeerMap, 0, sizeof(gWifi.httPeerMap));
    memset(gWifi.connSsid, 0, sizeof(gWifi.connSsid));
    memset(gWifi.connBssid, 0, sizeof(gWifi.connBssid));
    gWifi.connSsidLen = 0u;
    gWifi.connFreqMhz = 0u;
    gWifi.connAid = 0u;
    gWifi.connEnterprise = false;
    gWifi.connAkm = opd2515_wpa2::kRsnAkmPsk;
    gWifi.connPmf = false;
    gWifi.enterpriseMskPending = false;
    gWifi.enterpriseMskReady = false;
    gWifi.enterpriseMskLen = 0u;
    gWifi.enterpriseEarlyKeyDrops = 0u;
    gWifi.enterpriseEapolTxReject = 0u;
    memset(gWifi.enterprisePmk, 0, sizeof(gWifi.enterprisePmk));
    gWifi.connBwMhz = 20u;
    gWifi.connHe = false;
    gWifi.connHe160 = false;
    gWifi.connHasHeCap = false;
    gWifi.connHeCap = {};
    gWifi.connHeOps = 0u;
    gWifi.staReoPool.reset();
    wifiAwdlUniClear(false);
    gWifi.awdlAddba = {};
    gWifi.awdlHeard = 0u;
    if (gWifi.lock) {
        IOLockLock(gWifi.lock);
        gWifi.awdlUni.firmwareStopped(wifiNowMs());
        for (auto &t : gWifi.pendAwdlActTx) t.used = false;
        for (auto &r : gWifi.pendAwdlPeerReq) r.used = false;
        gWifi.pendScan.pending = false;
        gWifi.pendConn.pending = false;
        gWifi.awdlOffTxHead = gWifi.awdlOffTxTail = gWifi.awdlOffTxCount = 0u;
        gWifi.awdlDefer.clear();
        IOLockUnlock(gWifi.lock);
    } else {
        gWifi.pendScan.pending = false;
        gWifi.pendConn.pending = false;
        gWifi.awdlOffTxHead = gWifi.awdlOffTxTail = gWifi.awdlOffTxCount = 0u;
        gWifi.awdlDefer.clear();
    }
    gWifi.staState = OPD_STA_OFF;
}

extern "C" __attribute__((noinline))
void opd2515_wifi_format_diag(char *buf, uint32_t bufCap) {
    if (!buf || bufCap < 16u) return;
    static OpdStage6WifiDiag sS6;
    memset(&sS6, 0, sizeof(sS6));
    opd2515_stage6_get_wifi_diag(&sS6);

    uint8_t en0Mac[6] = {};
    bool hasEn0 = opd2515_ethernet_get_mac(en0Mac);
    bool macMatch = hasEn0 && (memcmp(en0Mac, gWifi.macAddr, 6u) == 0);
    bool attached = opd2515_wifi_net_is_attached();

    uint32_t h = sS6.healthBits;
    if (gWifi.lastSocWakeRc == 0) h |= OPD_WHEALTH_SOC_WAKE_OK;
    if (gWifi.htcReady)           h |= OPD_WHEALTH_HTC_OK;
    if (gWifi.httVerOk)           h |= OPD_WHEALTH_HTT_OK;
    if (gWifi.wmiReady)           h |= OPD_WHEALTH_WMI_OK;
    if (macMatch)                 h |= OPD_WHEALTH_MAC_MATCH;
    if (gWifi.dpReady)            h |= OPD_WHEALTH_DP_OK;
    if (gWifi.mgmtRxSrngReady)    h |= OPD_WHEALTH_MGMT_SRNG_OK;
    if (gWifi.chanListSent)       h |= OPD_WHEALTH_CHANLIST_OK;
    if (gWifi.vdevCreated)        h |= OPD_WHEALTH_VDEV_OK;
    if (attached)                 h |= OPD_WHEALTH_ATTACHED;
    if (gWifi.awdlVdevUp)         h |= OPD_WHEALTH_AWDL_OK;

    int off = snprintf(
        buf, bufCap,
        "v=1 st=%u h=0x%04x att=%u ret=%u wmiSt=%u wake=%d "
        "mac=%02x:%02x:%02x:%02x:%02x:%02x match=%u "
        "dp=%u htt=%u srng=%u vdev=%u aps=%u scan=%u "
        "rpmhD0=%u qmi=%u/%u/%u ce=%u/%u cred=%u vTo=%u/%u sStop=%u offCh=%u",
        static_cast<uint32_t>(gWifi.staState), h, attached ? 1u : 0u, gWifi.initRetries,
        gWifi.wmiInitStatus, gWifi.lastSocWakeRc,
        gWifi.macAddr[0], gWifi.macAddr[1], gWifi.macAddr[2],
        gWifi.macAddr[3], gWifi.macAddr[4], gWifi.macAddr[5],
        macMatch ? 1u : 0u,
        gWifi.dpReady ? 1u : 0u, gWifi.httVerOk ? 1u : 0u, gWifi.mgmtRxSrngReady ? 1u : 0u,
        gWifi.vdevCreated ? 1u : 0u, gWifi.numAps, gWifi.scanActive ? 1u : 0u,
        opd2515_rpmh_get_done0_count(),
        sS6.qmiDropCnt, sS6.qmiTruncCnt, sS6.qmiStaleTxnCnt,
        gWifi.ceTxFullCnt, gWifi.ceRxTruncDrop, gWifi.wmiCreditStallCnt,
        gWifi.vdevStopTimeoutCnt, gWifi.peerDelTimeoutCnt, gWifi.scanStopSentCnt,
        gWifi.mgmtOffChanBleed);
    if (off < 0 || static_cast<uint32_t>(off) >= bufCap) return;

    // rx: ms since the last unicast frame, -1 for none; tx: unicast frames sent since; pend: not reported as finished.
    // dis, roam: how many since boot, and the last reason. quiet, since boot: silences found, connections
    // ended because the AP did not answer the firmware's SA Queries. grp, since boot: the AP's group frames decrypted and not,
    // other frames not decrypted, those without an 802.11 header, group keys found lost (GroupFrameWatch), frames with a group
    // destination the AP sent to us alone.
    const StaTraffic &t = gWifi.staTraffic;
    const int tn = snprintf(buf + off, bufCap - static_cast<uint32_t>(off), " en0=rx:%lld,tx:%u,pend:%u dis=%u/%u roam=%u/%u quiet=%u/%u grp=%u/%u/%u/%u/%u/%u",
                            static_cast<long long>(t.rxAge(wifiNowMs())), t.sentSinceRx(), wifiStaTxPending(),
                            t.disconnects, t.disconnectReason, t.roams, t.roamReason,
                            gWifi.quietCount, gWifi.saQueryLost,
                            gWifi.grpRead, gWifi.grpMissed, gWifi.grpOther, gWifi.grpNotRaw, gWifi.groupWatch.lost, gWifi.grpToUs);
    if (tn < 0 || static_cast<uint32_t>(tn) >= bufCap - static_cast<uint32_t>(off)) return;
    off += tn;

    uint32_t total = gWifi.diagRing.nextSeq;
    uint32_t show = total < 4u ? total : 4u;
    int n = snprintf(buf + off, bufCap - static_cast<uint32_t>(off), " hist=[");
    if (n > 0) off += n;
    for (uint32_t i = 0u; i < show && static_cast<uint32_t>(off) + 24u < bufCap; ++i) {
        uint32_t seq = total - show + 1u + i;
        const OpdWifiJoinEvent &ev = gWifi.diagRing.entries[(seq - 1u) % OPD_WIFI_DIAG_HIST_CAP];
        n = snprintf(buf + off, bufCap - static_cast<uint32_t>(off),
                     "%s#%u:%s/%u@%u(a%u,e%u/%u)'%s'",
                     i ? " " : "", ev.seq, opd_wifi_diag_stage_name(ev.stage),
                     ev.status, ev.freqMhz, ev.akm, ev.eapolRx, ev.eapolTx, ev.ssid);
        if (n > 0) off += n;
    }
    if (static_cast<uint32_t>(off) + 2u < bufCap) {
        buf[off++] = ']';
        buf[off] = '\0';
    }
}

static bool parseHexOrDecU32(const char **pp, uint32_t *out);

// `s6 wifi awdl park [auto|off|force|visits <1-4>|dwell <20-64 ms>|lead <0-10000 us>]`. False when `a` is another command.
static bool wifiAwdlParkCmd(const char *a) {
    if (strncmp(a, "park", 4) != 0 || (a[4] != 0 && a[4] != ' ')) return false;
    const char *p = a + 4;
    while (*p == ' ') p++;
    uint32_t v = 0u;
    const auto value = [&](const char *name, uint32_t lo, uint32_t hi) {
        const size_t n = strlen(name);
        if (strncmp(p, name, n) != 0) return false;
        const char *number = p + n;
        return parseHexOrDecU32(&number, &v) && *number == 0 && v >= lo && v <= hi;
    };
    auto &pk = gWifi.awdlPark;
    if (*p == 0) {
    } else if (strcmp(p, "auto") == 0 || strcmp(p, "on") == 0) pk.setPolicy(opd2515_awdl::AwdlPark::kPolicyAuto);
    else if (strcmp(p, "off") == 0) pk.setPolicy(opd2515_awdl::AwdlPark::kPolicyOff);
    else if (strcmp(p, "force") == 0) pk.setPolicy(opd2515_awdl::AwdlPark::kPolicyForce);
    else if (value("visits ", 1u, 4u)) { gWifi.awdlParkMaxVisits = v; gWifi.awdlParkMaskMs = 0u; }
    else if (value("dwell ", 20u, 64u)) gWifi.awdlVisit.dwellMs = v;
    else if (value("lead ", 0u, 10000u)) gWifi.awdlVisit.leadUs = v;
    else sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl park [auto|off|force|visits <1-4>|dwell <20-64 ms>|lead <0-10000 us>]\r\n");
    wifiAwdlDumpPark();
    return true;
}

// `s6 wifi awdl narrow [off|on|auto|rejoin <20|full>]`. False when `a` is another command.
__attribute__((noinline))
static bool wifiAwdlNarrowCmd(const char *a) {
    using opd2515_awdl::AwdlNarrow;
    if (strcmp(a, "narrow") != 0 && strncmp(a, "narrow ", 7) != 0) return false;
    const char *p = a + 6;
    while (*p == ' ') p++;
    const bool only20 = strcmp(p, "rejoin 20") == 0;
    if (strcmp(p, "off") == 0) gWifi.awdlNarrow.set(AwdlNarrow::kOff);
    else if (strcmp(p, "on") == 0) gWifi.awdlNarrow.set(AwdlNarrow::kOn);
    else if (strcmp(p, "auto") == 0) gWifi.awdlNarrow.set(AwdlNarrow::kAuto);
    else if (only20 || strcmp(p, "rejoin full") == 0) {
        gWifi.joinOnly20 = only20;
        opd2515_wifi_req_disconnect();
        opd2515_wifi_net_on_manual_leave();
        sm8845_usbcon_printf("[wifi] disconnect signaled, macOS joins again with %s\r\n", only20 ? "20 MHz only" : "the full width");
        return true;
    } else if (*p != 0) {
        sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl narrow [off|on|auto|rejoin <20|full>] (en0 to 20 MHz: always, or during an AWDL transfer; "
                             "rejoin associates again)\r\n");
        return true;
    }
    if (*p != 0) IOSleep(300); // the worker sends the command
    wifiAwdlDumpNarrow();
    return true;
}

// `s6 wifi awdl nocabq [0|1]` and `idlemif [0|1]`. False when `a` is another command.
__attribute__((noinline))
static bool wifiAwdlSwitchCmd(const char *a) {
    const bool cabq = strncmp(a, "nocabq", 6) == 0;
    if (!cabq && strncmp(a, "idlemif", 7) != 0) return false;
    const char *p = a + (cabq ? 6 : 7);
    if (*p != 0 && *p != ' ') return false;
    uint32_t v = 0u;
    if (*p != 0 && parseHexOrDecU32(&p, &v) && v <= 1u && *p == 0) {
        if (cabq) gWifi.awdlNoCabq.want = static_cast<uint8_t>(v);
        else gWifi.awdlIdleMif = v != 0u;
    }
    sm8845_usbcon_printf("[awdl] nocabq=%u (1: DISABLE_CABQ, 0x86, for vdev 1) idlemif=%u (1: an idle awdl0 answers near devices at once)\r\n",
                         gWifi.awdlNoCabq.want, gWifi.awdlIdleMif ? 1u : 0u);
    if (gWifi.awdlNoCabq.need) sm8845_usbcon_printf("[awdl] txmode 4 sets DISABLE_CABQ to 1 in any case\r\n");
    return true;
}

// The argument of `s6 wifi awdl txrate`. `now` is the present rate, of which one of the two parts stays.
__attribute__((noinline))
static bool wifiParseAwdlTxRate(const char *p, uint32_t now, uint32_t *out) {
    while (*p == ' ') p++;
    const auto last = [&](uint32_t *v) {
        if (!parseHexOrDecU32(&p, v)) return false;
        while (*p == ' ') p++;
        return *p == 0;
    };
    const uint32_t type = now & kOffchanTypeData;
    uint32_t v = 0u;
    if (strncmp(p, "type ", 5u) == 0) {
        p += 5;
        if (!last(&v) || v > 1u || now == 0u) return false;
        *out = (now & ~kOffchanTypeData) | (v ? kOffchanTypeData : 0u);
        return true;
    }
    const bool vht = strncmp(p, "vht ", 4u) == 0;
    if (vht || strncmp(p, "ht ", 3u) == 0) {
        p += vht ? 4 : 3;
        uint32_t mcs = 0u, nss = 0u, bw = 0u;
        if (!parseHexOrDecU32(&p, &mcs) || !parseHexOrDecU32(&p, &nss) || !last(&bw)) return false;
        const uint32_t code = offchanRateCode(vht ? kOffchanVht : kOffchanHt, mcs, nss, bw);
        *out = code | type;
        return code != 0u;
    }
    if (!last(&v) || (v != 0u && offchanOfdmMcsMask(v) == 0u)) return false;
    *out = v ? v | type : 0u;
    return true;
}

static bool parseHexOrDecU32(const char **pp, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) return false;
    uint32_t base = 10u;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16u; p += 2; }
    uint32_t v = 0u;
    bool any = false;
    while (*p && *p != ' ' && *p != '\t') {
        uint32_t d = 99u;
        if (*p >= '0' && *p <= '9') d = static_cast<uint32_t>(*p - '0');
        else if (base == 16u && *p >= 'a' && *p <= 'f') d = static_cast<uint32_t>(*p - 'a' + 10);
        else if (base == 16u && *p >= 'A' && *p <= 'F') d = static_cast<uint32_t>(*p - 'A' + 10);
        if (d >= base) break;
        v = v * base + d;
        any = true;
        p++;
    }
    *pp = p;
    if (any) *out = v;
    return any;
}

__attribute__((noinline))
static bool wifiHandleHotDebugCmd(const char *subcmd) {
    if (strcmp(subcmd, "qstats") == 0 || strncmp(subcmd, "qstats ", 7) == 0) {
        uint32_t tid = 0u;
        if (subcmd[6] == ' ') {
            const char *value = subcmd + 7;
            if (!parseHexOrDecU32(&value, &tid) || *value || tid > 15u) tid = 0u;
        }
        if (!gWifi.staReoPool.offsetForTid(tid)) {
            sm8845_usbcon_printf("[wifi] qstats tid=%u not associated\r\n", tid);
            return true;
        }
        uint64_t qIova = wifiPeerReoQdescIova(0u, gWifi.connBssid, static_cast<uint8_t>(tid));
        gWifi.reoStatusLogQuota = 4u;
        bool ok = wifiReoSendGetQueueStats(qIova);
        for (uint32_t ms = 0u; ms < 40u && gWifi.reoStatusLogQuota == 4u; ms += 2u) {
            IOSleep(2);
            dpReapReoStatus();
        }
        sm8845_usbcon_printf("[wifi] qstats tid=%u q=0x%llx sent=%u reaped=%u\r\n",
                             tid, static_cast<unsigned long long>(qIova), ok ? 1u : 0u, gWifi.dpReoStReaped);
        return true;
    }
    if (strcmp(subcmd, "ba") == 0 || strncmp(subcmd, "ba ", 3) == 0) {
        if (subcmd[2] == ' ') {
            const char *value = subcmd + 3;
            uint32_t limit = 0u;
            if (!strcmp(value, "on")) limit = 64u;
            else if (strcmp(value, "off") && (strlen(value) > 3 || !parseHexOrDecU32(&value, &limit) ||
                     *value || limit < 2u || limit > 256u)) {
                sm8845_usbcon_printf("[wifi] usage: s6 wifi ba [off|on|2..256]\r\n");
                return true;
            }
            __atomic_store_n(&gWifi.allowStaBa, static_cast<uint16_t>(limit), __ATOMIC_RELEASE);
        }
        dpReapReoStatus();
        sm8845_usbcon_printf("[wifi] STA BA next=%u cur=%u pool=%u/%u(act=%u) sw1Ok=%llu excOk=%llu(u=%llu m=%llu b=%llu dup=%llu)\r\n",
                             static_cast<unsigned>(__atomic_load_n(&gWifi.allowStaBa, __ATOMIC_ACQUIRE)),
                             static_cast<unsigned>(gWifi.staBaForJoin),
                             gWifi.staReoPool.cursor, gWifi.staReoPool.capacity, gWifi.staReoPool.activeCount(),
                             (unsigned long long)gWifi.dpRxSw1Ok, (unsigned long long)gWifi.dpRxExcOk,
                             (unsigned long long)gWifi.dpRxExcUcast, (unsigned long long)gWifi.dpRxExcMcast,
                             (unsigned long long)gWifi.dpRxExcBcast, (unsigned long long)gWifi.dpRxReoDupDrop);
        sm8845_usbcon_printf("[wifi] DP rxErr=%llu rxRel=%llu link=%llu(retFail=%llu) sw2wbmFree=%u txOk=%llu sw1=%u/%u exc=%u/%u\r\n",
                             (unsigned long long)gWifi.dpRxErr, (unsigned long long)gWifi.dpRxRel,
                             (unsigned long long)gWifi.dpRxLinkDescs, (unsigned long long)gWifi.dpRxLinkReturnFail,
                             dpSw2WbmFreeSlots(),
                             (unsigned long long)gWifi.dpTxOk,
                             shownHead(gWifi.dpReo2Sw1), gWifi.dpReo2Sw1.tp,
                             shownHead(gWifi.dpReoExc), gWifi.dpReoExc.tp);
        sm8845_usbcon_printf("[wifi] ring heads, register ahead/had to help: sent=%u/%u rx=%u/%u rxExc=%u/%u rxRel=%u/%u reoSt=%u/%u ce2=%u/%u\r\n",
                             gWifi.dpWbm2Sw0.head.late, gWifi.dpWbm2Sw0.head.rescues, gWifi.dpReo2Sw1.head.late, gWifi.dpReo2Sw1.head.rescues,
                             gWifi.dpReoExc.head.late, gWifi.dpReoExc.head.rescues, gWifi.dpWbm2Sw3.head.late, gWifi.dpWbm2Sw3.head.rescues,
                             gWifi.dpReoSt.head.late, gWifi.dpReoSt.head.rescues, gWifi.ce2.status.head.late, gWifi.ce2.status.head.rescues);
        for (uint32_t i = 0; i < 4u; ++i) {
            uint32_t count = __atomic_load_n(&gWifi.reoStatus[i], __ATOMIC_RELAXED);
            if (count) sm8845_usbcon_printf("[wifi] REO execution=%u count=%u\r\n", i, count);
        }
        for (uint32_t i = 0; i < 32u; ++i) {
            uint32_t count = __atomic_load_n(&gWifi.reoErrors[i], __ATOMIC_RELAXED);
            if (count) sm8845_usbcon_printf("[wifi] REO error=%u count=%u\r\n", i, count);
        }
        return true;
    }
    if (strcmp(subcmd, "clear") == 0) {
        gWifi.htcShortRxCount = 0u; gWifi.htcEp0RxCount = 0u;
        gWifi.htcOtherEpRxCount = 0u; gWifi.htcBundleRxCount = 0u;
        gWifi.wmiUnknownEvtCount = 0u; gWifi.numUnkEvts = 0u;
        sm8845_usbcon_printf("[wifi] event counters cleared\r\n");
        return true;
    }
    if (strncmp(subcmd, "trace", 5) == 0) {
        uint32_t en = gWifi.traceEvents ? 0u : 1u;
        const char *p = subcmd + 5;
        (void)parseHexOrDecU32(&p, &en);
        gWifi.traceEvents = (en != 0u);
        sm8845_usbcon_printf("[wifi] WMI event trace=%u\r\n", gWifi.traceEvents ? 1u : 0u);
        return true;
    }
    if (strncmp(subcmd, "pdev ", 5) == 0) {
        uint32_t pid = 0u, val = 0u;
        const char *p = subcmd + 5;
        if (parseHexOrDecU32(&p, &pid) && parseHexOrDecU32(&p, &val)) {
            uint8_t buf[0x10u];
            uint32_t len = buildWmiPdevSetParamCmd(buf, gWifi.vdevPdevId, pid, val);
            bool ok = wmiSendCmd(kWmiCmdPdevSetParam, buf, len);
            sm8845_usbcon_printf("[wifi] WMI PDEV_SET_PARAM(pdev=%u, id=0x%x, val=0x%x) -> %u\r\n",
                                 gWifi.vdevPdevId, pid, val, ok ? 1u : 0u);
        } else {
            sm8845_usbcon_printf("[wifi] usage: s6 wifi pdev <param_id> <val>\r\n");
        }
        return true;
    }
    if (strncmp(subcmd, "vdev ", 5) == 0) {
        uint32_t pid = 0u, val = 0u;
        const char *p = subcmd + 5;
        if (parseHexOrDecU32(&p, &pid) && parseHexOrDecU32(&p, &val)) {
            bool ok = wmiSetVdevParam(pid, val);
            sm8845_usbcon_printf("[wifi] WMI VDEV_SET_PARAM(vdev=0, id=0x%x, val=0x%x) -> %u\r\n",
                                 pid, val, ok ? 1u : 0u);
        } else {
            sm8845_usbcon_printf("[wifi] usage: s6 wifi vdev <param_id> <val>\r\n");
        }
        return true;
    }
    if (strncmp(subcmd, "reg ", 4) == 0) {
        uint32_t rd = 0x30u, d2 = 0x30u, d5 = 0x30u;
        const char *p = subcmd + 4;
        if (parseHexOrDecU32(&p, &rd)) {
            if (!parseHexOrDecU32(&p, &d2)) d2 = rd;
            if (!parseHexOrDecU32(&p, &d5)) d5 = rd;
            uint32_t len = buildWmiPdevSetRegdomainCmd(
                gWifi.wmiTlvBuf, gWifi.vdevPdevId, rd, static_cast<uint16_t>(d2), static_cast<uint16_t>(d5), 0x10u, 0x10u);
            bool ok = wmiSendCmd(kWmiCmdPdevSetRegdomain, gWifi.wmiTlvBuf, len);
            sm8845_usbcon_printf("[wifi] WMI PDEV_SET_REGDOMAIN(pdev=%u, rd=0x%x, 2g=0x%x, 5g=0x%x) -> %u\r\n",
                                 gWifi.vdevPdevId, rd, d2, d5, ok ? 1u : 0u);
        }
        return true;
    }
    if (strncmp(subcmd, "country ", 8) == 0) {
        const char *cc = subcmd + 8;
        while (*cc == ' ') cc++;
        if (cc[0] && cc[1]) {
            uint8_t initBuf[0x10u], curBuf[0x0cu];
            uint32_t l1 = buildWmiSetInitCountryCmd(initBuf, gWifi.vdevPdevId, cc);
            bool ok1 = wmiSendCmd(kWmiCmdSetInitCountry, initBuf, l1);
            IOSleep(30);
            uint32_t l2 = buildWmiSetCurrentCountryCmd(curBuf, gWifi.vdevPdevId, cc);
            bool ok2 = wmiSendCmd(kWmiCmdSetCurrentCountry, curBuf, l2);
            sm8845_usbcon_printf("[wifi] WMI COUNTRY('%c%c', pdev=%u) init=%u cur=%u\r\n",
                                 cc[0], cc[1], gWifi.vdevPdevId, ok1 ? 1u : 0u, ok2 ? 1u : 0u);
        }
        return true;
    }
    if (strncmp(subcmd, "hwmode ", 7) == 0) {
        uint32_t mode = 0u;
        const char *p = subcmd + 7;
        if (parseHexOrDecU32(&p, &mode)) {
            uint8_t buf[0x10u];
            uint32_t len = buildWmiPdevSetHwModeCmd(buf, gWifi.vdevPdevId, mode);
            bool ok = wmiSendCmd(kWmiCmdPdevSetHwMode, buf, len);
            sm8845_usbcon_printf("[wifi] WMI PDEV_SET_HW_MODE(pdev=%u, mode=%u) -> %u\r\n",
                                 gWifi.vdevPdevId, mode, ok ? 1u : 0u);
        }
        return true;
    }
    if (strncmp(subcmd, "ant ", 4) == 0) {
        uint32_t tx = 2u, rx = 2u;
        const char *p = subcmd + 4;
        if (parseHexOrDecU32(&p, &tx)) {
            if (!parseHexOrDecU32(&p, &rx)) rx = tx;
            uint8_t buf[0x0cu];
            uint32_t len = buildWmiPdevSetAntennaModeCmd(buf, gWifi.vdevPdevId,
                                                         static_cast<uint16_t>(tx), static_cast<uint16_t>(rx));
            bool ok = wmiSendCmd(kWmiCmdPdevSetAntennaMode, buf, len);
            sm8845_usbcon_printf("[wifi] WMI PDEV_SET_ANTENNA_MODE(pdev=%u, tx=%u, rx=%u) -> %u\r\n",
                                 gWifi.vdevPdevId, tx, rx, ok ? 1u : 0u);
        }
        return true;
    }
    if (strcmp(subcmd, "wakeup") == 0) {
        uint8_t buf[8];
        uint32_t len = buildWmiWowHostWakeupCmd(buf, false);
        bool ok = wmiSendCmd(kWmiCmdWowHostWakeup, buf, len);
        sm8845_usbcon_printf("[wifi] WMI WOW_HOSTWAKEUP_FROM_SLEEP(0x13005) -> %u\r\n", ok ? 1u : 0u);
        return true;
    }
    if (strncmp(subcmd, "coex ", 5) == 0) {
        uint32_t ctype = 0u, a[6] = {};
        const char *p = subcmd + 5;
        if (parseHexOrDecU32(&p, &ctype)) {
            for (uint32_t i = 0; i < 6u; ++i) (void)parseHexOrDecU32(&p, &a[i]);
            uint8_t buf[0x24u];
            uint32_t len = buildWmiCoexConfigCmd(buf, 0u, ctype, a[0], a[1], a[2], a[3], a[4], a[5]);
            bool ok = wmiSendCmd(kWmiCmdCoexConfig, buf, len);
            sm8845_usbcon_printf("[wifi] WMI COEX_CONFIG(type=%u, a=%u/%u/%u/%u/%u/%u) -> %u\r\n",
                                 ctype, a[0], a[1], a[2], a[3], a[4], a[5], ok ? 1u : 0u);
        } else {
            sm8845_usbcon_printf("[wifi] usage: s6 wifi coex <type> [a1..a6]\r\n");
        }
        return true;
    }
    if (strcmp(subcmd, "sae") == 0 || strncmp(subcmd, "sae ", 4) == 0) {
        if (subcmd[3] == ' ') {
            const char *v = subcmd + 4;
            while (*v == ' ') v++;
            if (strcmp(v, "on") == 0 || strcmp(v, "1") == 0) gWifi.saeEnabled = true;
            else if (strcmp(v, "off") == 0 || strcmp(v, "0") == 0) gWifi.saeEnabled = false;
        }
        sm8845_usbcon_printf("[wifi] WPA3-SAE=%u (active akm=%u pmf=%u h2e=%u igtk=%u saq=%u)\r\n",
                             gWifi.saeEnabled ? 1u : 0u, gWifi.connAkm, gWifi.connPmf ? 1u : 0u,
                             gWifi.connH2e ? 1u : 0u, gWifi.wpa2.hasIgtk ? 1u : 0u, gWifi.rxSaQueryCount);
        return true;
    }
    if (strcmp(subcmd, "he") == 0 || strncmp(subcmd, "he ", 3) == 0) {
        if (subcmd[2] == ' ') {
            const char *v = subcmd + 3;
            while (*v == ' ') v++;
            if (strcmp(v, "on") == 0 || strcmp(v, "1") == 0) gWifi.heEnabled = true;
            else if (strcmp(v, "off") == 0 || strcmp(v, "0") == 0) gWifi.heEnabled = false;
        }
        sm8845_usbcon_printf("[wifi] 802.11ax HE=%u (active he=%u he160=%u vht80=%u bw=%u MHz)\r\n",
                             gWifi.heEnabled ? 1u : 0u, gWifi.connHe ? 1u : 0u, gWifi.connHe160 ? 1u : 0u,
                             gWifi.connVht80 ? 1u : 0u, gWifi.connBwMhz);
        return true;
    }
    if (strcmp(subcmd, "regcc") == 0) {
        wifiDumpRegChanListCc("cached");
        return true;
    }
    if (strcmp(subcmd, "temp") == 0) {
        uint8_t buf[0x0cu];
        uint32_t seq0 = __atomic_load_n(&gWifi.tempEvtSeq, __ATOMIC_ACQUIRE);
        uint32_t len = buildWmiPdevGetTempCmd(buf, gWifi.vdevPdevId);
        bool ok = wmiSendCmd(kWmiCmdPdevGetTemp, buf, len);
        for (uint32_t ms = 0; ok && ms < 300u; ms += 10u) {
            if (__atomic_load_n(&gWifi.tempEvtSeq, __ATOMIC_ACQUIRE) != seq0) break;
            IOSleep(10);
        }
        if (__atomic_load_n(&gWifi.tempEvtSeq, __ATOMIC_ACQUIRE) == seq0) {
            sm8845_usbcon_printf("[wifi] WMI PDEV_GET_TEMP sent=%u (no 0x4008 reply within 300ms)\r\n", ok ? 1u : 0u);
        }
        return true;
    }
    if (strcmp(subcmd, "tsf") == 0 || strncmp(subcmd, "tsf ", 4) == 0) {
        uint32_t vdevId = 0u, action = 4u;
        if (subcmd[3] == ' ') {
            const char *p = subcmd + 4;
            if (parseHexOrDecU32(&p, &vdevId)) {
                (void)parseHexOrDecU32(&p, &action);
            }
        }
        uint8_t buf[0x14u];
        uint32_t seq0 = __atomic_load_n(&gWifi.tsfEvtSeq, __ATOMIC_ACQUIRE);
        uint32_t len = buildWmiVdevTsfTstampActionCmd(buf, vdevId, action);
        bool ok = wmiSendCmd(kWmiCmdVdevTsfTstampAction, buf, len);
        for (uint32_t ms = 0; ok && ms < 350u; ms += 10u) {
            if (__atomic_load_n(&gWifi.tsfEvtSeq, __ATOMIC_ACQUIRE) != seq0) break;
            IOSleep(10);
        }
        if (__atomic_load_n(&gWifi.tsfEvtSeq, __ATOMIC_ACQUIRE) == seq0) {
            sm8845_usbcon_printf("[wifi] WMI VDEV_TSF_TSTAMP_ACTION(vdev=%u, act=%u) sent=%u (no 0x5005 reply within 350ms)\r\n",
                                 vdevId, action, ok ? 1u : 0u);
        }
        return true;
    }
    if (strcmp(subcmd, "awdl") == 0 || strncmp(subcmd, "awdl ", 5) == 0) {
        const char *a = (subcmd[4] == ' ') ? (subcmd + 5) : "status";
        while (*a == ' ') a++;
        if (strcmp(a, "status") == 0 || !*a) {
            wifiAwdlDumpStatus();
            return true;
        }
        if (strcmp(a, "peers") == 0) {
            wifiAwdlDumpPeers();
            return true;
        }
        if (strcmp(a, "caps") == 0 || strncmp(a, "caps ", 5) == 0) {
            const char *p = a + 4;
            while (*p == ' ') p++;
            auto c = gWifi.awdlCaps;
            uint32_t v = 0u;
            const auto value = [&](const char *name) {
                const size_t n = strlen(name);
                if (strncmp(p, name, n) != 0) return false;
                const char *number = p + n; // `p` stays: only an empty argument is a query
                return parseHexOrDecU32(&number, &v) && *number == 0;
            };
            bool ok = true;
            if (strcmp(p, "default") == 0) c = {};
            else if (value("ht ") && (v == 8u || v == 9u)) c.htLong = v == 9u;
            else if (value("vht ") && v <= 1u) c.vht = v != 0u;
            else if (value("ver ") && v >= 0x10u && v <= 0xffu) c.version = static_cast<uint8_t>(v);
            else ok = *p == 0;
            if (ok) gWifi.awdlCaps = c;
            else sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl caps [ht <8|9>|vht <0|1>|ver <0x10-0xff>|default]\r\n");
            sm8845_usbcon_printf("[awdl] our MIF: ht tlv=%u bytes, vht=%u, version=0x%02x\r\n", gWifi.awdlCaps.htLong ? 9u : 8u,
                                 gWifi.awdlCaps.vht ? 1u : 0u, gWifi.awdlCaps.version);
            return true;
        }
        if (strncmp(a, "txmode ", 7) == 0) {
            uint32_t m = 0u;
            const char *p = a + 7;
            if (parseHexOrDecU32(&p, &m) && m <= kAwdlTxModeDirect) {
                gWifi.awdlDataTxMode = m;
                gWifi.awdlNoCabq.need = m == kAwdlTxModeDirect;
                const char *label = (m == 0u) ? "AUTO(MCC,GROUP->OFFCHAN,SAME->TCL)" :
                                    ((m == 1u) ? "FORCE_OFFCHAN_0x7009" :
                                     ((m == 2u) ? "FORCE_TCL_BANK1_RAW" :
                                      ((m == kAwdlTxModeRing) ? "AUTO(MCC->RING+OFFCHAN,GROUP->OFFCHAN,SAME->TCL)" :
                                       "AUTO(MCC->TCL,GROUP->OFFCHAN,SAME->TCL)")));
                sm8845_usbcon_printf("[awdl] data txmode=%u (%s)\r\n", gWifi.awdlDataTxMode, label);
            } else {
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl txmode <0=auto|1=offchan|2=tcl|3=auto with the ring across channels|4=auto with the ring across channels, no second path>\r\n");
            }
            return true;
        }
        if (strncmp(a, "txrate ", 7) == 0) {
            const bool automatic = strcmp(a + 7, "auto") == 0, old = strcmp(a + 7, "old") == 0;
            uint32_t rate = opd2515_awdl::kAwdlUniOfdmMbps;
            if (!automatic && !old && !wifiParseAwdlTxRate(a + 7, gWifi.awdlUniRate, &rate)) {
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl txrate <auto|old> (auto is the default; old: single frames at %u Mbit/s, default tune)\r\n",
                                     opd2515_awdl::kAwdlUniOfdmMbps);
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl txrate <0=default|6|9|12|18|24|36|48|54>\r\n");
                sm8845_usbcon_printf("[awdl]        s6 wifi awdl txrate <vht <mcs 0-9>|ht <mcs 0-7>> <nss 1-2> <bw 20|40|80> (80 only vht)\r\n");
                sm8845_usbcon_printf("[awdl]        s6 wifi awdl txrate type <0=management|1=data>, not with rate 0\r\n");
                return true;
            }
            wifiEnsureLocks();
            IOLockLock(gWifi.lock);
            gWifi.awdlUniRate = rate;
            gWifi.awdlTxAuto = automatic;
            if (old) gWifi.awdlUni.tune = {};
            if (automatic) {
                for (auto &flow : gWifi.awdlUni.flows) flow.fit = {};
            }
            gWifi.awdlUni.fastTx.again();
            IOLockUnlock(gWifi.lock);
            wifiAwdlDumpFast();
            return true;
        }
        if (strcmp(a, "tune") == 0 || strncmp(a, "tune ", 5) == 0) {
            const char *p = a + 4;
            while (*p == ' ') p++;
            char name[12] = {};
            for (uint32_t i = 0u; i < sizeof(name) - 1u && *p && *p != ' '; ++i) name[i] = *p++;
            uint32_t v = 0u;
            const bool haveValue = parseHexOrDecU32(&p, &v);
            while (*p == ' ') p++;
            bool ok = true;
            wifiEnsureLocks();
            IOLockLock(gWifi.lock);
            if (strcmp(name, "default") == 0) gWifi.awdlUni.tune = {};
            else if (strcmp(name, "clear") == 0) {
                gWifi.awdlUni.meter = {};
                const auto stopped = gWifi.awdlUni.fastTx.stop; // only `txrate` and `tune` turn it on again
                gWifi.awdlUni.fastTx = {};
                gWifi.awdlUni.fastTx.stop = stopped;
                gWifi.awdlRxMeter = {};
                gWifi.awdlRxFormat = {};
                gWifi.en0RxFormat = {};
                gWifi.awdlUni.ringStats = {};
                gWifi.awdlUni.away.clearSeen();
                gWifi.awdlTxFormat = {};
                gWifi.awdlPaths.clear();
                gWifi.awdlQueuePaths.clear();
                gWifi.awdlDeferLate = gWifi.awdlDeferMoved = 0u;
            }
            else if (name[0] != 0) ok = haveValue && *p == 0 && gWifi.awdlUni.tune.set(name, v);
            if (ok && strncmp(name, "off", 3u) == 0) gWifi.awdlTxAuto = false;
            if (ok && (strcmp(name, "default") == 0 || strncmp(name, "off", 3u) == 0)) gWifi.awdlUni.fastTx.again();
            IOLockUnlock(gWifi.lock);
            if (!ok) {
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl tune [flow <1-24>|total <1-24>|hold <0-500 ms>|holdmax <0-500 ms>|tail <0-32 TU>|"
                                     "head <0-32 TU>|period <10-2000 TU>|slow <0-64 failures>|default|clear]\r\n");
                sm8845_usbcon_printf("[awdl]        for txmode 3: tune [ring <1-24>|ringtotal <1-24>|lead <0-32 TU>|back <0-32 TU>|ringhold <0-500 ms>|"
                                     "ringoff <10-64000 ms>|queue <8-192>|amsdu <1-2>]\r\n");
                sm8845_usbcon_printf("[awdl]        for 0x7009: tune [offamsdu <1-5>|offlen <3839|7935>|offself <0|1>], which end txrate auto, and tune fast <1-8> for it\r\n");
                sm8845_usbcon_printf("[awdl]        for a shared channel: tune sametail <0-32 TU>; for devices with at most %u slots on it: tune cold <0-64 TU>, 0=off; "
                                     "tune busy <0-5000 ms>: with data acknowledged this recently, %u and not %u refused management frames restart vdev 1\r\n",
                                     opd2515_awdl::AwdlEngineState::kSparseSlots, opd2515_awdl::AwdlRestarts::kBusyErrors,
                                     opd2515_awdl::AwdlRestarts::kErrors);
            }
            wifiAwdlDumpTune();
            return true;
        }
        if (wifiAwdlSwitchCmd(a) || wifiAwdlNarrowCmd(a) || wifiAwdlParkCmd(a)) return true;
        uint32_t op = WifiCtrlState::kAwdlOpNone;
        uint32_t arg0 = 0u, arg1 = 0u;
        if (strcmp(a, "start") == 0 || strncmp(a, "start ", 6) == 0) {
            op = WifiCtrlState::kAwdlOpStart;
            if (a[5] == ' ') { const char *p = a + 6; (void)parseHexOrDecU32(&p, &arg0); }
        } else if (strcmp(a, "stop") == 0) {
            op = WifiCtrlState::kAwdlOpStop;
        } else if (strncmp(a, "chan ", 5) == 0) {
            op = WifiCtrlState::kAwdlOpChan;
            const char *p = a + 5;
            if (!parseHexOrDecU32(&p, &arg0)) {
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl chan <mhz>\r\n");
                return true;
            }
        } else if (strcmp(a, "psf") == 0) {
            op = WifiCtrlState::kAwdlOpPsf;
        } else if (strncmp(a, "roc ", 4) == 0) {
            op = WifiCtrlState::kAwdlOpRoc;
            const char *p = a + 4;
            if (!parseHexOrDecU32(&p, &arg0)) {
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl roc <mhz> [ms]\r\n");
                return true;
            }
            (void)parseHexOrDecU32(&p, &arg1);
        } else if (strncmp(a, "mif ", 4) == 0 || strncmp(a, "reoq ", 5) == 0) {
            const bool mif = a[0] == 'm';
            op = mif ? WifiCtrlState::kAwdlOpMif : WifiCtrlState::kAwdlOpReoq;
            const char *p = a + (mif ? 4 : 5);
            if (!parseHexOrDecU32(&p, &arg0) || (!mif && !parseHexOrDecU32(&p, &arg1))) {
                sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl <mif <n of awdl peers>|reoq <n of hw[n]> <tid>>\r\n");
                return true;
            }
        } else {
            sm8845_usbcon_printf("[awdl] usage: s6 wifi awdl <start [mhz]|stop|status|peers|mif <n>|reoq <hw> <tid>|caps|txmode|txrate|tune|nocabq|idlemif|narrow|park|psf|chan <mhz>|roc <mhz> [ms]>\r\n");
            return true;
        }
        uint32_t seq0 = __atomic_load_n(&gWifi.awdlCmdDoneSeq, __ATOMIC_ACQUIRE);
        gWifi.pendAwdlArg0 = arg0;
        gWifi.pendAwdlArg1 = arg1;
        __atomic_store_n(&gWifi.pendAwdlOp, op, __ATOMIC_RELEASE);
        for (uint32_t ms = 0; ms < 1500u; ms += 10u) {
            if (__atomic_load_n(&gWifi.awdlCmdDoneSeq, __ATOMIC_ACQUIRE) != seq0) break;
            IOSleep(10);
        }
        return true;
    }
    if (strcmp(subcmd, "stats") == 0 || strncmp(subcmd, "stats ", 6) == 0) {
        uint32_t mask = 0x04u; // PDEV (0x4)
        if (subcmd[5] == ' ') {
            const char *p = subcmd + 6;
            (void)parseHexOrDecU32(&p, &mask);
        }
        uint8_t buf[0x18u];
        uint32_t seq0 = __atomic_load_n(&gWifi.statsEvtSeq, __ATOMIC_ACQUIRE);
        uint32_t len = buildWmiRequestStatsCmd(buf, mask, 0u, gWifi.vdevPdevId);
        bool ok = wmiSendCmd(kWmiCmdRequestStats, buf, len);
        for (uint32_t ms = 0; ok && ms < 400u; ms += 10u) {
            if (__atomic_load_n(&gWifi.statsEvtSeq, __ATOMIC_ACQUIRE) != seq0) break;
            IOSleep(10);
        }
        if (__atomic_load_n(&gWifi.statsEvtSeq, __ATOMIC_ACQUIRE) == seq0) {
            sm8845_usbcon_printf("[wifi] WMI REQUEST_STATS(0x%x) sent=%u (no 0x1d004 reply within 400ms)\r\n",
                                 mask, ok ? 1u : 0u);
        }
        return true;
    }
    if (strncmp(subcmd, "wow ", 4) == 0) {
        // Suspends the firmware for `ms` with macOS running, to see whether the Wi-Fi processor sleeps.
        const char *p = subcmd + 4;
        uint32_t cfg = 0u, ms = 0u, flags = 0u;
        if (!parseHexOrDecU32(&p, &cfg) || !parseHexOrDecU32(&p, &ms) || ms > 20000u) {
            sm8845_usbcon_printf("[wifi] usage: s6 wifi wow <cfg: 1 block tx|2 wake events|4 filter|8 no pause|16 keep awdl|32 idle ps|64 magic packet> <ms> [flags]\r\n");
            return true;
        }
        (void)parseHexOrDecU32(&p, &flags);
        gWifiWowCfg = cfg;
        gWifiWowFlags = flags;
        const int rc = opd2515_wifi_chip_sleep();
        if (rc == 0) {
            IOSleep(ms);
            opd2515_wifi_chip_wake();
        }
        sm8845_usbcon_printf("[wifi] wow test: cfg=0x%x flags=0x%x rc=%d tries=%u ack=%u\r\n", cfg, flags, rc,
                             gWifiWowTries, gWifiWowAck);
        return true;
    }
    if (strcmp(subcmd, "recover") == 0) {
        if (opd2515_wifi_net_retry_offline()) {
            sm8845_usbcon_printf("[wifi] offline WPSS retry queued on worker thread\r\n");
            return true;
        }
        if (!__atomic_load_n(&gWifi.ceReady, __ATOMIC_ACQUIRE)) {
            sm8845_usbcon_printf("[wifi] recover ignored (ceReady=0)\r\n");
            return true;
        }
        opd_wifi_fault_note(WF_FAULT, WF_NONE); // manual injection, no ring sample
        __atomic_store_n(&gRingFault, true, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[wifi] fault injected; WPSS recovery queued on worker thread\r\n");
        return true;
    }
    if (strcmp(subcmd, "ps") == 0 || strncmp(subcmd, "ps ", 3) == 0) {
        if (strcmp(subcmd, "ps on") == 0) {
            __atomic_store_n(&gWifi.staPsAutoEnable, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gWifi.pendStaPsOp, 2u, __ATOMIC_RELEASE);
            for (uint32_t ms = 0u; ms < 120u && __atomic_load_n(&gWifi.pendStaPsOp, __ATOMIC_ACQUIRE) != 0u; ms += 4u) {
                IOSleep(4);
            }
            const bool en = __atomic_load_n(&gWifi.staPsEnabled, __ATOMIC_ACQUIRE);
            sm8845_usbcon_printf("[wifi] STA powersave ON (auto=1, active=%u)\r\n", en ? 1u : 0u);
        } else if (strcmp(subcmd, "ps off") == 0) {
            __atomic_store_n(&gWifi.staPsAutoEnable, false, __ATOMIC_RELEASE);
            __atomic_store_n(&gWifi.pendStaPsOp, 1u, __ATOMIC_RELEASE);
            for (uint32_t ms = 0u; ms < 120u && __atomic_load_n(&gWifi.pendStaPsOp, __ATOMIC_ACQUIRE) != 0u; ms += 4u) {
                IOSleep(4);
            }
            const bool en = __atomic_load_n(&gWifi.staPsEnabled, __ATOMIC_ACQUIRE);
            sm8845_usbcon_printf("[wifi] STA powersave OFF (auto=0, active=%u)\r\n", en ? 1u : 0u);
        } else {
            const bool en = __atomic_load_n(&gWifi.staPsEnabled, __ATOMIC_ACQUIRE);
            const bool au = __atomic_load_n(&gWifi.staPsAutoEnable, __ATOMIC_ACQUIRE);
            sm8845_usbcon_printf("[wifi] STA powersave=%s auto=%u (usage: s6 wifi ps on|off)\r\n",
                                 en ? "on" : "off", au ? 1u : 0u);
        }
        return true;
    }
    if (strncmp(subcmd, "keepalive ", 10) == 0) {
        uint32_t sec = 30u;
        const char *p = subcmd + 10;
        (void)parseHexOrDecU32(&p, &sec);
        bool ok = wifiSetStaKeepalive(sec);
        sm8845_usbcon_printf("[wifi] STA keepalive method=1 interval=%us -> %u\r\n", sec, ok ? 1u : 0u);
        return true;
    }
    if (strcmp(subcmd, "diag on") == 0) {
        __atomic_store_n(&gWifi.diagAutoDisable, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gWifi.pendDbglogOff, false, __ATOMIC_RELEASE);
        bool ok = wifiSetDbglogEnable(true);
        sm8845_usbcon_printf("[wifi] WPSS dbglog ON -> %u\r\n", ok ? 1u : 0u);
        return true;
    }
    if (strcmp(subcmd, "link") == 0 || strcmp(subcmd, "link gone") == 0) {
        // As after a beacon miss. "gone" ends the connection when the check works.
        __atomic_store_n(&gWifi.pendLinkTest, subcmd[4] ? 2u : 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[wifi] link check requested\r\n");
        return true;
    }
    if (strcmp(subcmd, "link auto on") == 0 || strcmp(subcmd, "link auto off") == 0) {
        const bool on = subcmd[11] == 'n';
        opd2515_wifi_set_auto_rejoin(on);
        sm8845_usbcon_printf("[wifi] reconnect when the AP disowns the tablet and does not answer the firmware's SA Queries: %s\r\n", on ? "on" : "off");
        return true;
    }
    if (strcmp(subcmd, "diag off") == 0) {
        __atomic_store_n(&gWifi.diagAutoDisable, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gWifi.pendDbglogOff, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gWifi.diagDumpQuota, 0u, __ATOMIC_RELEASE);
        bool ok = wifiSetDbglogEnable(false);
        sm8845_usbcon_printf("[wifi] WPSS dbglog OFF -> %u\r\n", ok ? 1u : 0u);
        return true;
    }
    if (strcmp(subcmd, "diag") == 0 || strncmp(subcmd, "diag ", 5) == 0) {
        uint32_t n = 3u;
        if (subcmd[4] == ' ') {
            const char *p = subcmd + 5;
            (void)parseHexOrDecU32(&p, &n);
        }
        if (n == 0u) n = 1u;
        if (n > 8u) n = 8u;
        __atomic_store_n(&gWifi.diagDumpQuota, n, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gWifi.dbglogEnabled, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gWifi.diagAutoDisable, true, __ATOMIC_RELEASE);
            (void)wifiSetDbglogEnable(true);
        }
        sm8845_usbcon_printf("[wifi] armed diag dump for next %u WMI_DIAG/CE7 packets (ce7Rx=%u, dbglog=%u)\r\n",
                             n, gWifi.ce7RxCount, __atomic_load_n(&gWifi.dbglogEnabled, __ATOMIC_ACQUIRE) ? 1u : 0u);
        return true;
    }
    return false;
}

__attribute__((noinline))
static void wifiPrintStaTraffic() {
    const StaTraffic &t = gWifi.staTraffic;
    sm8845_usbcon_printf("[wifi] en0 unicast: last rx %lld ms ago (-1: none since link up), sent since=%u, tx unfinished=%u, total rx=%u tx=%u | "
                         "disconnect frames=%u (last reason %u) roam events=%u (last reason %u)\r\n",
                         static_cast<long long>(t.rxAge(wifiNowMs())), t.sentSinceRx(), wifiStaTxPending(), t.received(), t.sent(),
                         t.disconnects, t.disconnectReason, t.roams, t.roamReason);
    sm8845_usbcon_printf("[wifi] en0 quiet=%u | SA Query by the firmware: %s, sent on this connection=%u, connections ended=%u\r\n", gWifi.quietCount,
                         __atomic_load_n(&gWifi.saQueryOn, __ATOMIC_ACQUIRE) ? "on" : "off", gWifi.saQuerySent ? 1u : 0u, gWifi.saQueryLost);
    const GroupFrameWatch &w = gWifi.groupWatch;
    // AP group frames decrypted, not (key index of the last), other undecrypted frames, those without an 802.11 header, frames
    // with a group destination the AP sent to us alone; under the key installed last: installed, one decrypted, armed, missed
    // since, missed ones a decrypted one followed; group keys lost
    sm8845_usbcon_printf("[wifi] grp read=%u missed=%u key=%u other=%u noHdr=%u toUs=%u | key=%u read=%u armed=%u missed=%u vlan=%u | lost=%u\r\n",
                         gWifi.grpRead, gWifi.grpMissed, gWifi.grpMissedKey, gWifi.grpOther, gWifi.grpNotRaw, gWifi.grpToUs,
                         w.keyed ? 1u : 0u, w.read ? 1u : 0u, w.armed ? 1u : 0u, w.missed, w.others, w.lost);
}

extern "C" void opd2515_wifi_run_cmd(const char *subcmd) {
    if (!subcmd || !subcmd[0]) return;
    sm8845_usbcon_printf("\r\n[wifi] cmd: '%s'\r\n", subcmd);

    if (strcmp(subcmd, "ce dump") == 0) { wifiDumpCeRegs("manual"); return; }
    if (strcmp(subcmd, "dp dump") == 0) { wifiDumpDpRegs("manual"); return; }
    if (strcmp(subcmd, "status") == 0) {
        sm8845_usbcon_printf("[wifi] state=%u ce=%u htc=%u wmi=%u dp=%u htt=%u aps=%u mgmt=%u(drop=%u/%u/%u/%u,offCh=%u) ssid='%.*s' freq=%u bw=%u he=%u akm=%u pmf=%u igtk=%u rssi=%d aid=%u tx=%llu/%llu(r0=%u,re=%u) rx=%llu eapol=%u/%u saq=%u entEarlyDrop=%u entTxRej=%u eapolForeign=%u\r\n",
                             gWifi.staState, gWifi.ceReady ? 1u : 0u, gWifi.htcReady ? 1u : 0u,
                             gWifi.wmiReady ? 1u : 0u, gWifi.dpReady ? 1u : 0u, gWifi.httVerOk ? 1u : 0u,
                             gWifi.numAps, gWifi.mgmtRxCount,
                             gWifi.mgmtDropShort, gWifi.mgmtDropCrc, gWifi.mgmtDropNoTlv, gWifi.mgmtDropOther,
                             gWifi.mgmtOffChanBleed,
                             gWifi.connSsidLen, reinterpret_cast<const char *>(gWifi.connSsid),
                             gWifi.connFreqMhz, gWifi.connBwMhz, gWifi.connHe ? 1u : 0u,
                             gWifi.connAkm, gWifi.connPmf ? 1u : 0u, gWifi.wpa2.hasIgtk ? 1u : 0u,
                             static_cast<int>(gWifi.connRssiDbm), gWifi.connAid,
                             (unsigned long long)gWifi.dpTxOk, (unsigned long long)gWifi.dpTxComp,
                             gWifi.txRelHist[0],
                             static_cast<uint32_t>(gWifi.dpTxComp) - gWifi.txRelHist[0],
                             (unsigned long long)gWifi.dpRxOk, gWifi.eapolRxCount, gWifi.eapolTxCount,
                             gWifi.rxSaQueryCount, gWifi.enterpriseEarlyKeyDrops, gWifi.enterpriseEapolTxReject,
                             gWifi.eapolFrom.foreign);
        wifiPrintStaTraffic();
        wifiDumpEventStats();
        static char sDiagBuf[768];
        opd2515_wifi_format_diag(sDiagBuf, sizeof(sDiagBuf));
        sm8845_usbcon_printf("[wifi] diag: %s\r\n", sDiagBuf);
        return;
    }
    if (wifiHandleHotDebugCmd(subcmd)) return;
    if (strcmp(subcmd, "dp") == 0) {
        if (!opd2515_wifi_ensure_mission()) return;
        if (!wifiRunWmiInitAndVdev()) return;
        wifiDumpDpRegs("post-dp");
        return;
    }
    if (strcmp(subcmd, "ce") == 0 || strcmp(subcmd, "ce direct") == 0) {
        gWifi.dbMode = kDbDirect;
        if (opd2515_wifi_ensure_mission()) { (void)wifiInitCe(); wifiDumpCeRegs("post-ce"); }
        return;
    }
    if (strcmp(subcmd, "htc") == 0 || strcmp(subcmd, "htc flow") == 0 || strcmp(subcmd, "htc noflow") == 0) {
        gWifi.disableCreditFlow = (strcmp(subcmd, "htc noflow") == 0);
        if (opd2515_wifi_ensure_mission()) (void)wifiRunHtcHandshake();
        return;
    }
    if (strcmp(subcmd, "wmi") == 0 || strncmp(subcmd, "wmi ", 4) == 0) {
        if (subcmd[3] == ' ' && subcmd[4] >= '0' && subcmd[4] <= '3') {
            gWifi.vdevPdevId = static_cast<uint32_t>(subcmd[4] - '0');
            gWifi.vdevCreated = false;
        }
        if (opd2515_wifi_net_retry_offline()) {
            sm8845_usbcon_printf("[wifi] offline WPSS retry queued on worker thread\r\n");
            return;
        }
        if (opd2515_wifi_ensure_mission()) (void)wifiRunWmiInitAndVdev();
        return;
    }
    if (strcmp(subcmd, "scan") == 0 || strncmp(subcmd, "scan ", 5) == 0 ||
        strcmp(subcmd, "pscan") == 0 || strncmp(subcmd, "pscan ", 6) == 0 ||
        strcmp(subcmd, "rescan") == 0) {
        if (!gWifi.workerStarted) opd2515_wifi_autostart();
        for (uint32_t ms = 0; ms < 15000u && !gWifi.vdevCreated; ms += 50u) IOSleep(50);
        if (!gWifi.vdevCreated) {
            sm8845_usbcon_printf("[wifi] scan failed: VDEV not ready\r\n");
            return;
        }
        bool passive = (strncmp(subcmd, "pscan", 5) == 0);
        uint32_t oneFreq = 0u;
        if (strncmp(subcmd, "scan ", 5) == 0) {
            const char *p = subcmd + 5;
            (void)parseHexOrDecU32(&p, &oneFreq);
        } else if (strncmp(subcmd, "pscan ", 6) == 0) {
            const char *p = subcmd + 6;
            (void)parseHexOrDecU32(&p, &oneFreq);
        }
        uint32_t prevSeq = __atomic_load_n(&gWifi.scanDoneSeq, __ATOMIC_ACQUIRE);
        wifiEnsureLocks();
        IOLockLock(gWifi.lock);
        memset(&gWifi.pendScan, 0, sizeof(gWifi.pendScan));
        gWifi.pendScan.passive = passive;
        gWifi.pendScan.wildcard = true;
        if (oneFreq) {
            gWifi.pendScan.freqs[0] = oneFreq;
            gWifi.pendScan.numFreqs = 1u;
        } else if (passive) {
            gWifi.pendScan.freqs[0] = 2412u;
            gWifi.pendScan.freqs[1] = 2437u;
            gWifi.pendScan.freqs[2] = 2462u;
            gWifi.pendScan.numFreqs = 3u;
        }
        gWifi.pendScan.pending = true;
        IOLockUnlock(gWifi.lock);
        for (uint32_t ms = 0; ms < 6000u; ms += 20u) {
            if (__atomic_load_n(&gWifi.scanDoneSeq, __ATOMIC_ACQUIRE) != prevSeq) break;
            IOSleep(20);
        }
        wifiPrintScanTable();
        return;
    }
    if (strncmp(subcmd, "join ", 5) == 0) {
        if (!gWifi.workerStarted) opd2515_wifi_autostart();
        for (uint32_t ms = 0; ms < 15000u && !gWifi.vdevCreated; ms += 50u) IOSleep(50);
        const char *p = subcmd + 5;
        while (*p == ' ') p++;
        const char *sp = strchr(p, ' ');
        size_t slen = sp ? static_cast<size_t>(sp - p) : strlen(p);
        const char *psk = nullptr;
        size_t plen = 0u;
        if (sp) {
            psk = sp + 1;
            while (*psk == ' ') psk++;
            plen = strlen(psk);
        }
        if (slen == 0u || slen > 32u || plen > 64u) {
            sm8845_usbcon_printf("[wifi] usage: s6 wifi join <ssid> [passphrase]\r\n");
            return;
        }
        uint32_t prevSeq = __atomic_load_n(&gWifi.connDoneSeq, __ATOMIC_ACQUIRE);
        opd2515_wifi_net_note_manual_join();
        if (opd2515_wifi_req_connect(reinterpret_cast<const uint8_t *>(p), static_cast<uint8_t>(slen),
                                     nullptr, psk, static_cast<uint32_t>(plen)) == 0) {
            for (uint32_t ms = 0; ms < 12000u; ms += 50u) {
                if (__atomic_load_n(&gWifi.connDoneSeq, __ATOMIC_ACQUIRE) != prevSeq) break;
                IOSleep(50);
            }
            sm8845_usbcon_printf("[wifi] join result=%d state=%u\r\n", gWifi.lastConnResult, gWifi.staState);
        }
        return;
    }
    if (strcmp(subcmd, "leave") == 0) {
        opd2515_wifi_req_disconnect();
        opd2515_wifi_net_on_manual_leave();
        sm8845_usbcon_printf("[wifi] disconnect signaled\r\n");
        return;
    }
    sm8845_usbcon_printf("[wifi] usage: s6 wifi <ce|htc|wmi|dp [dump]|scan|rescan|join <ssid> [psk]|leave|status>\r\n");
}

// ---- AWDL C ABI Bridge (Opd2515WifiAwdl.cpp <-> WCN7750 SNOC vdev 1) ----
extern "C" void opd2515_wifi_awdl_set_events(const struct opd_awdl_driver_events *events) {
    gWifi.awdlEvents = events;
}

extern "C" int opd2515_wifi_awdl_configure(int enable, uint32_t oper_mode, const uint8_t *mac) {
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    gWifi.pendAwdlCfgEn = enable;
    gWifi.pendAwdlCfgMode = oper_mode;
    if (mac) {
        memcpy(gWifi.pendAwdlCfgMac, mac, 6u);
        gWifi.pendAwdlCfgHasMac = true;
    } else {
        gWifi.pendAwdlCfgHasMac = false;
    }
    gWifi.pendAwdlCfg = true;
    IOLockUnlock(gWifi.lock);
    return 0;
}

// The sequence in force, which the get of APPLE80211_IOC_AWDL_SYNC_CHANNEL_SEQUENCE reports: the country's default
// (`requested` 0) or one a client set (`requested` 1). Only the latter counts for parking; the default withdraws it.
extern "C" int opd2515_wifi_awdl_set_chanseq(const uint16_t *freqs, size_t count, int requested) {
    if (!freqs || count == 0u) return -EINVAL;
    uint8_t n = static_cast<uint8_t>(count > 16u ? 16u : count);
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    // A slot without a channel (0) is one the sequence leaves empty; it replaces what the slot had before.
    for (uint8_t i = 0; i < 16u; ++i) {
        const uint16_t f = i < n ? freqs[i] : 0u;
        const uint8_t ch = opd2515_awdl::freqMhzToChan(f);
        gWifi.awdlChanSeqFreqs[i] = f;
        gWifi.awdl.chanSeq[i] = ch;
        gWifi.awdlWantSeq[i] = requested ? ch : 0u;
    }
    gWifi.awdlChanSeqCount = n;
    gWifi.awdlWantSeqSet = requested != 0;
    IOLockUnlock(gWifi.lock);
    return 0;
}

extern "C" void opd2515_wifi_awdl_set_demand(uint32_t awdlTraffic) {
    __atomic_store_n(&gWifi.awdlTrafficActive, awdlTraffic, __ATOMIC_RELEASE);
}

extern "C" void opd2515_wifi_awdl_status_get(struct opd_awdl_status *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled          = gWifi.awdlEnabled ? 1u : 0u;
    out->sync_enabled     = gWifi.awdlVdevUp ? 1u : 0u;
    out->is_master        = gWifi.awdl.isMaster ? 1u : 0u;
    out->dist_to_master   = gWifi.awdl.distToMaster;
    out->oper_mode        = gWifi.awdlOperMode;
    out->current_freq_mhz = gWifi.awdlFreqMhz;
    out->self_metric      = gWifi.awdl.selfMetric;
    out->master_metric    = gWifi.awdl.topMasterMetric;
    out->master_counter   = gWifi.awdl.masterCounter;
    memcpy(out->master_mac, gWifi.awdl.topMaster, 6u);
    memcpy(out->chanseq, gWifi.awdl.chanSeq, 16u);
    out->tx_psf           = gWifi.awdl.txPsfTotal;
    out->tx_mif           = gWifi.awdl.txMifTotal;
    out->rx_psf           = gWifi.awdl.rxPsfTotal;
    out->rx_mif           = gWifi.awdl.rxMifTotal;
    out->tx_data          = gWifi.awdl.txDataTotal;
    out->rx_data          = gWifi.awdl.rxDataTotal;
    out->rx_dropped       = gWifi.awdl.drops.dataRxNotData + gWifi.awdl.drops.dataRxBadLlc + gWifi.awdl.drops.dataRxShort;
    uint64_t nowMs = wifiNowMs();
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < opd2515_awdl::kAwdlMaxPeers && cnt < OPD_AWDL_MAX_PEERS; ++i) {
        const auto &p = gWifi.awdl.peers[i];
        if (!p.inUse) continue;
        auto &d = out->peers[cnt++];
        memcpy(d.mac, p.mac, 6u);
        d.rssi_dbm      = static_cast<int8_t>(p.lastRssi);
        d.version       = p.peerVer ? p.peerVer : 0x42u;
        d.last_freq_mhz = static_cast<uint16_t>(p.lastFreqMhz);
        d.age_ms        = (nowMs >= p.lastSeenMs) ? static_cast<uint32_t>(nowMs - p.lastSeenMs) : 0u;
    }
    out->peer_count = cnt;
}

extern "C" void opd2515_wifi_awdl_country_get(char cc[3]) {
    if (!cc) return;
    if (gWifi.lastRegCc.alpha2[0] >= 'A' && gWifi.lastRegCc.alpha2[0] <= 'Z' &&
        gWifi.lastRegCc.alpha2[1] >= 'A' && gWifi.lastRegCc.alpha2[1] <= 'Z') {
        cc[0] = gWifi.lastRegCc.alpha2[0];
        cc[1] = gWifi.lastRegCc.alpha2[1];
        cc[2] = '\0';
    } else {
        cc[0] = 'C'; cc[1] = 'N'; cc[2] = '\0';
    }
}

__attribute__((noinline))
static int wifiWowNotAsked(int rc) {
    sm8845_usbcon_printf("[wifi] wow not entered: rc=%d sta=%u scan=%u dp=%u fault=%u park=%u\r\n", rc, gWifi.staState,
                         gWifi.scanActive ? 1u : 0u, gWifi.dpReady ? 1u : 0u, ringFaulted() ? 1u : 0u, gWifiPark);
    return rc;
}

// Lets the Wi-Fi processor sleep. Its registers must not be touched until opd2515_wifi_chip_wake(), so the worker thread
// is parked and txLock stays held in between. Both calls must come from the same thread. Returns 0 when it may sleep.
static int wifiChipSleep(bool retry) {
    const uint32_t waitMs = retry ? kWifiParkAgainMs : kWifiParkWaitMs;
    const ChipSleepPath path = chipSleepPath(gWifi.staState == OPD_STA_UP, gWifi.staState <= OPD_STA_IDLE, gWifi.scanActive,
                                             gWifi.dpReady, ringFaulted());
    if (path == ChipSleepPath::kRefuse || !__atomic_load_n(&gWifi.ceReady, __ATOMIC_ACQUIRE)) return wifiWowNotAsked(-11);
    wifiEnsureLocks();
    // Only a running worker takes a request: one made during kWifiResume would be lost, and a second caller would wait for
    // a kWifiParked that the first one ends. Both waits are bounded, since macOS cannot finish going to sleep until then.
    uint32_t state = kWifiRun;
    gWifiWowRetry = retry;
    gWifiSleepPath = static_cast<uint32_t>(path);
    for (uint32_t ms = 0u; !__atomic_compare_exchange_n(&gWifiPark, &state, kWifiParkReq, false, __ATOMIC_ACQ_REL,
                                                        __ATOMIC_ACQUIRE); ms += 2u) {
        if (ms >= waitMs) return wifiWowNotAsked(-EBUSY);
        state = kWifiRun;
        IOSleep(2);
    }
    for (uint32_t ms = 0u; __atomic_load_n(&gWifiPark, __ATOMIC_ACQUIRE) != kWifiParked; ms += 2u) {
        state = kWifiParkReq;
        if (ms >= waitMs && __atomic_compare_exchange_n(&gWifiPark, &state, kWifiRun, false, __ATOMIC_ACQ_REL,
                                                                 __ATOMIC_ACQUIRE)) return wifiWowNotAsked(-ETIMEDOUT);
        IOSleep(2);
    }
    IOLockLock(gWifi.txLock);
    if (gWifiWowRc != 0) {
        const int32_t rc = gWifiWowRc;
        IOLockUnlock(gWifi.txLock);
        __atomic_store_n(&gWifiPark, kWifiResume, __ATOMIC_RELEASE);
        return rc;
    }
    const int rc = opd2515_wpss_smp2p_soc_wake(-1);
    if (rc != 0) opd2515_wifi_chip_wake();
    return rc;
}

extern "C" int opd2515_wifi_chip_sleep(void) {
    return wifiChipSleep(false);
}

// Once more after opd2515_wifi_chip_sleep() failed and while the system still sleeps. Refusals that
// come at once end it after about a second. Each of the two waits for the worker thread ends after kWifiParkAgainMs, so a
// worker that does not answer delays the caller by about 20 s.
extern "C" int opd2515_wifi_chip_sleep_again(void) {
    // A scan may have ended while no thread ran; the worker thread reads that first.
    for (uint32_t ms = 0u; ms < 300u && gWifi.scanActive; ms += 10u) IOSleep(10);
    return wifiChipSleep(true);
}

// Whether a magic packet ends the next opd2515_wifi_chip_sleep().
extern "C" void opd2515_wifi_wake_on_magic(bool on) {
    gWifiWowCfg = on ? gWifiWowCfg | kWowMagic : gWifiWowCfg & ~kWowMagic;
}

extern "C" void opd2515_wifi_chip_wake(void) {
    int rc = -1;
    for (unsigned i = 0u; i < 3u && rc != 0; ++i) rc = opd2515_wpss_smp2p_soc_wake(1);
    if (rc != 0) { // the worker restarts the Wi-Fi processor instead of touching a sleeping chip
        opd_wifi_fault_note(WF_FAULT, WF_NONE);
        __atomic_store_n(&gRingFault, true, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gWifi.txLock);
    __atomic_store_n(&gWifiPark, kWifiResume, __ATOMIC_RELEASE);
}

extern "C" void opd2515_wifi_awdl_sleep_quiesce_hw(void) {
    if (!opdAwdlQuiesce(gWifi.awdlEnabled || gWifi.awdlVdevUp, [](int enable, uint32_t mode) {
            (void)opd2515_wifi_awdl_configure(enable, mode, nullptr);
        })) return;
    uint32_t seq0 = __atomic_load_n(&gWifi.awdlCmdDoneSeq, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gWifi.pendAwdlSleep, true, __ATOMIC_RELEASE);
    for (uint32_t ms = 0; ms < 40u; ms += 2u) {
        if (__atomic_load_n(&gWifi.awdlCmdDoneSeq, __ATOMIC_ACQUIRE) != seq0) break;
        IOSleep(2);
    }
}

extern "C" int opd2515_wifi_awdl_tx_action(const uint8_t *dst_mac, uint32_t freq_mhz,
                                           const uint8_t *action_body, size_t len) {
    if (!action_body || len < 16u || len > 1600u) return -EINVAL;
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    const bool up = gWifi.awdlEnabled && gWifi.awdlVdevUp; // else the frame would wait for the next start
    int rc = up ? -ENOBUFS : -ENETDOWN;
    for (uint32_t i = 0; up && i < 4u; ++i) {
        if (!gWifi.pendAwdlActTx[i].used) {
            memcpy(gWifi.pendAwdlActTx[i].dst, dst_mac ? dst_mac : opd2515_awdl::kAwdlBcast, 6u);
            gWifi.pendAwdlActTx[i].freq = freq_mhz;
            gWifi.pendAwdlActTx[i].len  = static_cast<uint16_t>(len);
            memcpy(gWifi.pendAwdlActTx[i].body, action_body, len);
            gWifi.pendAwdlActTx[i].used = true;
            rc = 0;
            break;
        }
    }
    IOLockUnlock(gWifi.lock);
    return rc;
}

extern "C" int opd2515_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len) {
    if (len > sizeof(gWifi.awdlSvcTlvs)) len = sizeof(gWifi.awdlSvcTlvs);
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    if (tlvs && len > 0u) {
        memcpy(gWifi.awdlSvcTlvs, tlvs, len);
        gWifi.awdlSvcTlvsLen = static_cast<uint16_t>(len);
    } else {
        gWifi.awdlSvcTlvsLen = 0u;
    }
    IOLockUnlock(gWifi.lock);
    return 0;
}

extern "C" void opd2515_wifi_awdl_ensure_peer_hw(const uint8_t mac[6]) {
    if (!mac || (mac[0] & 1u) != 0u) return;
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    // A stopped interface forgets its devices. A restart keeps awdlEnabled, and the request waits for its end.
    if (!gWifi.awdlEnabled) {
        IOLockUnlock(gWifi.lock);
        return;
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        if (gWifi.pendAwdlPeerReq[i].used && memcmp(gWifi.pendAwdlPeerReq[i].mac, mac, 6u) == 0) {
            IOLockUnlock(gWifi.lock);
            return;
        }
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        if (!gWifi.pendAwdlPeerReq[i].used) {
            memcpy(gWifi.pendAwdlPeerReq[i].mac, mac, 6u);
            gWifi.pendAwdlPeerReq[i].used = true;
            break;
        }
    }
    IOLockUnlock(gWifi.lock);
}

extern "C" void opd2515_wifi_awdl_set_mac(const uint8_t mac[6]) {
    if (!mac || (mac[0] & 1u) != 0u) return;
    wifiEnsureLocks();
    IOLockLock(gWifi.lock);
    memcpy(gWifi.pendAwdlMac, mac, 6u);
    gWifi.pendAwdlMacChange = true;
    IOLockUnlock(gWifi.lock);
}

extern "C" int opd2515_wifi_awdl_tx_eth(const uint8_t *eth, size_t len) {
    if (!eth || len < 14u || len > 1514u) return -EINVAL;
    if (!gWifi.awdlVdevUp) {
        __atomic_fetch_add(&gWifi.awdlTxWhileDown, 1u, __ATOMIC_RELAXED);
        return -ENETDOWN;
    }
    uint8_t *raw = static_cast<uint8_t *>(IOMallocData(kAwdlRawBufBytes));
    if (!raw) return -ENOMEM;
    uint32_t rawLen = opd2515_awdl::encapEthToAwdlRaw80211(
        eth, static_cast<uint32_t>(len), opd2515_awdl::kAwdlBssid,
        gWifi.awdl.tx80211Seq++, gWifi.awdl.txDataSeq++,
        raw, kAwdlRawBufBytes, &gWifi.awdl.drops);
    if (!rawLen) {
        IOFreeData(raw, kAwdlRawBufBytes);
        return -EINVAL;
    }
    int rc = 0;
    const bool crossChan = wifiAwdlCrossChan();
    const bool direct = crossChan && gWifi.awdlDataTxMode == kAwdlTxModeDirect && (eth[0] & 1u) == 0u;
    bool queued = false;
    AwdlRingDev dev;
    if (direct && gWifi.lock) {
        IOLockLock(gWifi.lock);
        dev = wifiAwdlRingDev(eth);
        const bool wanted = opd2515_awdl::awdlHwWanted(gWifi.awdlHwPeers, kAwdlHwMaxPeers, gWifi.awdl.findPeer(eth), wifiNowMs());
        IOLockUnlock(gWifi.lock);
        if (wanted) opd2515_wifi_awdl_ensure_peer_hw(eth);
    } else if (!crossChan && gWifi.lock && __atomic_load_n(&gWifi.awdlUni.count, __ATOMIC_RELAXED) != 0u) {
        IOLockLock(gWifi.lock);
        queued = gWifi.awdlUni.waiting(eth);
        IOLockUnlock(gWifi.lock);
    }
    const AwdlTxPath path = awdlSelectDataTxPath(gWifi.awdlDataTxMode, crossChan, (eth[0] & 1u) != 0u, queued, dev);
    if (path == AwdlTxPath::kQueue) {
        // The worker sends it while the device is on the AWDL channel, and again if the firmware reports a failure.
        wifiEnsureLocks();
        IOLockLock(gWifi.lock);
        if (!gWifi.awdlEnabled || !gWifi.awdlVdevUp) rc = -ENETDOWN; // the queue has been or is about to be cleared
        else if (gWifi.awdlUni.add(eth, raw, static_cast<uint16_t>(rawLen), wifiNowMs())) {
            raw = nullptr;
            gWifi.awdlQueuePaths.sent(eth, wifiNowMs());
        } else rc = -ENOBUFS;
        IOLockUnlock(gWifi.lock);
    } else if (path == AwdlTxPath::kNow) {
        wifiEnsureLocks();
        IOLockLock(gWifi.lock);
        if (!gWifi.awdlEnabled || !gWifi.awdlVdevUp) {
            rc = -ENETDOWN; // as above
        } else if (gWifi.awdlOffTxCount < WifiCtrlState::kAwdlOffTxQSize) {
            auto &q = gWifi.pendAwdlOffTx[gWifi.awdlOffTxTail];
            q.len = static_cast<uint16_t>(rawLen);
            memcpy(q.frame, raw, rawLen);
            gWifi.awdlOffTxTail = (gWifi.awdlOffTxTail + 1u) & (WifiCtrlState::kAwdlOffTxQSize - 1u);
            gWifi.awdlOffTxCount++;
            rc = 0;
        } else {
            gWifi.awdlOffTxDropFull++;
            rc = -ENOBUFS;
        }
        IOLockUnlock(gWifi.lock);
    } else {
        // A unicast frame waits while its device is away, while older ones for the same device wait, and while the interface is
        // being restarted. In `txmode 4` it also waits for older ones in AwdlUniQueue, and while the ring has its share of frames.
        bool defer = false;
        if ((eth[0] & 1u) == 0u) {
            wifiEnsureLocks();
            IOLockLock(gWifi.lock);
            if (!gWifi.awdlEnabled || !gWifi.awdlVdevUp) {
                defer = true;
                rc = -ENETDOWN; // as above
            } else if (__atomic_load_n(&gWifi.awdlRingHeld, __ATOMIC_RELAXED) || gWifi.awdlDefer.waiting(eth) || !wifiAwdlMayRingNow(eth) ||
                       (direct && (gWifi.awdlUni.waiting(eth) || wifiAwdlRingFull()))) {
                defer = true;
                const int buf = gWifi.awdlDefer.add(eth, wifiNowMs());
                if (buf >= 0) {
                    auto &q = gWifi.awdlDeferQ[buf];
                    q.len = static_cast<uint16_t>(rawLen);
                    memcpy(q.frame, raw, rawLen);
                    gWifi.awdlDeferEnq++;
                } else {
                    gWifi.awdlDeferDropFull++;
                    rc = -ENOBUFS;
                }
            }
            IOLockUnlock(gWifi.lock);
        }
        if (!defer) {
            int txErr = wifiTxAwdlRawTcl(raw, rawLen);
            rc = txErr ? -txErr : 0;
        }
    }
    if (rc == 0) gWifi.awdlLastDataMs = wifiNowMs();
    if (raw) IOFreeData(raw, kAwdlRawBufBytes);
    return rc;
}
