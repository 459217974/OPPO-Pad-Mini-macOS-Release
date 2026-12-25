// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency Remoteproc, SMEM GLINK
// descriptor, QRTR RESUME_TX retry queue, and ADSP audio/sensor stall rules.
//
// Shared verbatim between kernel drivers (`Opd2515Rproc.cpp`, `Opd2515Sensors.cpp`,
// `Opd2515HwMon.cpp`) and host ASan+UBSan unit tests (`tests/telemetry_host_test.cpp`).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_rproc {

// Qualcomm SMP2P `slave-kernel` canonical status bits (matches Opd2515Rproc.cpp).
static constexpr uint32_t kSmp2pFatal    = 1u << 0;
static constexpr uint32_t kSmp2pReady    = 1u << 1;
static constexpr uint32_t kSmp2pHandover = 1u << 2;
static constexpr uint32_t kSmp2pStopAck  = 1u << 3;

// Skip waiting 1000 ms for `stop-ack` when WPSS is already in FATAL crash state or
// has already acknowledged stop; prevents starving ADSP on the shared rprocThread.
static inline bool shouldWaitWpssStopAck(uint32_t slaveBits) {
    return (slaveBits & (kSmp2pFatal | kSmp2pStopAck)) == 0u;
}

// Canonical Qualcomm SMEM item 478 GLINK descriptor layout:
//   d[0] = tx.tail (written by remote), d[1] = tx.head (written by APPS)
//   d[2] = rx.tail (written by APPS),   d[3] = rx.head (written by remote)
struct GlinkDescDecoded {
    uint32_t txTail;
    uint32_t txHead;
    uint32_t txPending;
    uint32_t rxTail;
    uint32_t rxHead;
    uint32_t rxPending;
    bool     txValid;
    bool     rxValid;
};

static inline void decodeGlinkDesc(uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3,
                                   uint32_t txLen, uint32_t rxLen,
                                   GlinkDescDecoded *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->txTail = d0;
    out->txHead = d1;
    out->rxTail = d2;
    out->rxHead = d3;
    if (txLen > 0u && d0 < txLen && d1 < txLen) {
        out->txValid = true;
        out->txPending = (d1 >= d0) ? (d1 - d0) : (txLen - d0 + d1);
    }
    if (rxLen > 0u && d2 < rxLen && d3 < rxLen) {
        out->rxValid = true;
        out->rxPending = (d3 >= d2) ? (d3 - d2) : (rxLen - d2 + d3);
    }
}

// Bounded zero-allocation QRTR RESUME_TX retry ring (deduplicated, zero silent drops).
static constexpr uint32_t kQrtrResumeQueueCap = 4u;

struct QrtrResumeEntry {
    uint32_t srcNode;
    uint32_t srcPort;
    uint32_t dstPort;
};

struct QrtrResumeQueue {
    QrtrResumeEntry slots[kQrtrResumeQueueCap];
    uint8_t  head;
    uint8_t  count;
    uint32_t retries;
    uint32_t drops;
};

static inline void qrtrResumeQueueReset(QrtrResumeQueue *q) {
    if (!q) return;
    memset(q, 0, sizeof(*q));
}

// Enqueues a failed RESUME_TX for deferred retry. Deduplicates identical endpoints.
// Returns true if queued (or already queued), false if full (increments `drops`).
static inline bool qrtrResumeQueuePush(QrtrResumeQueue *q,
                                       uint32_t srcNode,
                                       uint32_t srcPort,
                                       uint32_t dstPort) {
    if (!q) return false;
    q->retries++;
    for (uint8_t i = 0u; i < q->count && i < kQrtrResumeQueueCap; ++i) {
        const uint32_t idx = (static_cast<uint32_t>(q->head) + i) % kQrtrResumeQueueCap;
        if (q->slots[idx].srcNode == srcNode &&
            q->slots[idx].srcPort == srcPort &&
            q->slots[idx].dstPort == dstPort) {
            return true;
        }
    }
    if (q->count >= kQrtrResumeQueueCap) {
        q->drops++;
        return false;
    }
    const uint32_t tail = (static_cast<uint32_t>(q->head) + q->count) % kQrtrResumeQueueCap;
    q->slots[tail].srcNode = srcNode;
    q->slots[tail].srcPort = srcPort;
    q->slots[tail].dstPort = dstPort;
    q->count++;
    return true;
}

static inline bool qrtrResumeQueuePeek(const QrtrResumeQueue *q, QrtrResumeEntry *out) {
    if (!q || !out || q->count == 0u) return false;
    *out = q->slots[q->head % kQrtrResumeQueueCap];
    return true;
}

static inline void qrtrResumeQueuePop(QrtrResumeQueue *q) {
    if (!q || q->count == 0u) return;
    q->head = static_cast<uint8_t>((static_cast<uint32_t>(q->head) + 1u) % kQrtrResumeQueueCap);
    q->count--;
}

// Sends the queued replies in order until `send(entry)` returns false. An entry leaves the queue only after it was sent.
template <typename F>
static inline void qrtrResumeQueueFlush(QrtrResumeQueue *q, F send) {
    QrtrResumeEntry e = {};
    while (qrtrResumeQueuePeek(q, &e) && send(e)) qrtrResumeQueuePop(q);
}

// HwMon stall detection helpers (zero false positives on idle/sleeping systems).
static constexpr uint64_t kAudioStallThreshMs  = 3000ULL;
static constexpr uint64_t kSensorStallThreshMs = 5000ULL;

// The time from which a stream's silence counts. The driver pauses the streams while the screen is off, so the silence of a
// resumed stream starts at the resume and not at the last sample before the pause.
static inline uint64_t streamQuietSinceMs(uint64_t lastSampleMs, uint64_t resumeMs) {
    return lastSampleMs > resumeMs ? lastSampleMs : resumeMs;
}

static inline bool isAudioStalled(bool running,
                                  uint32_t inFlight,
                                  uint32_t minInFlight,
                                  uint64_t lastDoneMs,
                                  uint64_t nowMs,
                                  uint64_t threshMs = kAudioStallThreshMs,
                                  uint64_t *outStallMs = nullptr) {
    if (outStallMs) *outStallMs = 0ULL;
    if (!running || inFlight < minInFlight || lastDoneMs == 0ULL || nowMs <= lastDoneMs) {
        return false;
    }
    const uint64_t age = nowMs - lastDoneMs;
    if (outStallMs) *outStallMs = age;
    return age >= threshMs;
}

static inline bool isSensorStalled(bool accelActive,
                                   bool sleeping,
                                   uint32_t accelSamples,
                                   uint64_t lastSampleMs,
                                   uint64_t nowMs,
                                   uint64_t threshMs = kSensorStallThreshMs,
                                   uint64_t *outStaleMs = nullptr) {
    if (outStaleMs) *outStaleMs = 0ULL;
    if (!accelActive || sleeping || accelSamples == 0u || lastSampleMs == 0ULL || nowMs <= lastSampleMs) {
        return false;
    }
    const uint64_t age = nowMs - lastSampleMs;
    if (outStaleMs) *outStaleMs = age;
    return age >= threshMs;
}

// Sound goes to the ADSP in blocks of 10 ms, four at a time, silence included, and each one comes back when it has been played.
// When blocks are out and none comes back for two seconds, the sound has stopped for good.
struct SoundWatch {
    static constexpr uint32_t kQuietMs = 2000u;
    static constexpr uint32_t kReports = 8u;     // printed since boot; the cause of later stops is still looked for
    static constexpr uint32_t kGapMs   = 500u;   // nobody looked for longer than this (system sleep, a long command): not counted
    enum Event : uint8_t { kNone = 0u, kStopped = 1u, kBack = 2u };

    uint64_t lastMs;
    uint64_t done;
    uint32_t quietMs;
    uint32_t readThen, sentThen;
    uint32_t stops;
    bool     stopped;
    bool     dspReads, dspSends;   // in the second half of the quiet time, when `stopped` was set

    // running: the graphs play. doneNow: blocks that came back, ever. out: blocks at the DSP. dspRead: where the DSP reads in our
    // message queue. dspSent: messages from the DSP, for all services.
    Event step(uint64_t nowMs, bool running, uint64_t doneNow, uint32_t out, uint32_t dspRead, uint32_t dspSent) {
        const uint64_t past = nowMs > lastMs ? nowMs - lastMs : 0u;
        const uint32_t gap = (lastMs == 0u || past > kGapMs) ? 0u : static_cast<uint32_t>(past);
        lastMs = nowMs;
        const bool back = stopped && doneNow != done;
        if (doneNow != done || !running || out == 0u) {
            if (doneNow != done || !running) stopped = false;
            done = doneNow;
            quietMs = 0u;
            return back ? kBack : kNone;
        }
        if (stopped) return kNone;
        if (quietMs < kQuietMs / 2u) {
            readThen = dspRead;
            sentThen = dspSent;
        }
        quietMs += gap;
        if (quietMs < kQuietMs) return kNone;
        dspReads = dspRead != readThen;
        dspSends = dspSent != sentThen;
        stopped = true;
        ++stops;
        return kStopped;
    }

    // Whether the stop that was just noticed is printed.
    bool tells() const { return stops <= kReports; }
    // 1 = only the sound path is dead, 2 = the DSP does not answer; never 0, which means that the sound goes on.
    static uint32_t why(bool dspAnswers) { return dspAnswers ? 1u : 2u; }
};

// The memory of the sound blocks may be taken away from the DSP only when it has confirmed the end of everything that uses it.
// A DSP that touches it later faults, and that brings the whole SoC down (L-19). No answer, or a no, counts as "still in use".
static inline bool maySoundMemoryGo(uint32_t unconfirmed, bool linkUp, bool mapped, bool othersUseIt) {
    return unconfirmed == 0u && !othersUseIt && (linkUp || !mapped);
}

// Counts the users of something for as long as each one lives, whichever way its function returns.
struct InUse {
    volatile uint32_t &users;
    explicit InUse(volatile uint32_t &n) : users(n) { __atomic_fetch_add(&users, 1u, __ATOMIC_SEQ_CST); }
    ~InUse() { __atomic_fetch_sub(&users, 1u, __ATOMIC_SEQ_CST); }
    InUse(const InUse &) = delete;
    InUse &operator=(const InUse &) = delete;
};

// Sleeps until `seq` is no longer `seen` or `stop` is set. The caller looks at both again afterwards. Both are read once more after
// arm(), so that a wakeup sent just before it is not lost; whoever changes them wakes the event after the change.
template <class Wait>
static inline void waitForNews(const volatile uint32_t &seq, uint32_t seen, const volatile uint32_t &stop, Wait &&wait) {
    wait.arm();
    if (__atomic_load_n(&seq, __ATOMIC_ACQUIRE) != seen || __atomic_load_n(&stop, __ATOMIC_ACQUIRE) != 0u) wait.cancel();
    else wait.block();
}

// ---- Qualcomm GLINK SSR ("glink_ssr") wire protocol ----
// Standard 48-byte DO_CLEANUP request and 12-byte CLEANUP_DONE reply exchanged with
// peer DSPs (e.g. ADSP over pt[01]) so peers tear down direct SMEM GLINK partitions
// (e.g. pt[15] WPSS<->ADSP) cleanly after PAS_SHUTDOWN and before remoteproc restart.
static constexpr uint32_t kGlinkSsrVersion          = 0u;
static constexpr uint32_t kGlinkSsrDoCleanup        = 0u;
static constexpr uint32_t kGlinkSsrCleanupDone      = 1u;
static constexpr uint32_t kGlinkSsrNameCap          = 32u;
static constexpr uint32_t kGlinkSsrDoCleanupBytes   = 16u + kGlinkSsrNameCap; // 48 B
static constexpr uint32_t kGlinkSsrCleanupDoneBytes = 12u;

static inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}

static inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

static inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

static inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint32_t encodeGlinkSsrDoCleanup(uint32_t seqNum,
                                               const char *subsysName,
                                               uint8_t out[kGlinkSsrDoCleanupBytes]) {
    if (!subsysName || !subsysName[0] || !out) return 0u;
    uint32_t nameLen = 0u;
    while (subsysName[nameLen] != '\0' && nameLen < (kGlinkSsrNameCap - 1u)) nameLen++;
    memset(out, 0, kGlinkSsrDoCleanupBytes);
    wrLe32(out + 0u,  kGlinkSsrVersion);
    wrLe32(out + 4u,  kGlinkSsrDoCleanup);
    wrLe32(out + 8u,  seqNum);
    wrLe32(out + 12u, nameLen);
    memcpy(out + 16u, subsysName, nameLen);
    return kGlinkSsrDoCleanupBytes;
}

static inline bool decodeGlinkSsrCleanupDone(const uint8_t *data,
                                             uint32_t len,
                                             uint32_t *outSeqNum) {
    if (!data || len < kGlinkSsrCleanupDoneBytes) return false;
    if (rdLe32(data + 0u) != kGlinkSsrVersion) return false;
    if (rdLe32(data + 4u) != kGlinkSsrCleanupDone) return false;
    if (outSeqNum) *outSeqNum = rdLe32(data + 8u);
    return true;
}

// ---- Qualcomm QMI SSCTL (svc 0x002b, msg 0x0023 SUBSYS_EVENT_REQ) wire protocol ----
static constexpr uint32_t kQmiSvcSsctl             = 0x002bu;
static constexpr uint16_t kQmiSsctlSubsysEventReq  = 0x0023u;
static constexpr uint32_t kSsctlSubsysNameMax      = 15u;
static constexpr uint8_t  kQmiCtrlReq              = 0x00u;
static constexpr uint8_t  kQmiCtrlResp             = 0x02u;

enum SsctlSsrEvent : uint32_t {
    kSsctlBeforePowerup  = 0u,
    kSsctlAfterPowerup   = 1u,
    kSsctlBeforeShutdown = 2u,
    kSsctlAfterShutdown  = 3u,
};

enum SsctlEventDriven : uint32_t {
    kSsctlDrivenForced   = 0u,
    kSsctlDrivenGraceful = 1u,
};

// Encodes QMI SSCTL_SUBSYS_EVENT_REQ (0x0023):
//   TLV 0x01: u8 name_len + ASCII name (QMI_DATA_LEN + VAR_LEN_ARRAY, max 15 B)
//   TLV 0x02: u32 event (0=BEFORE_POWERUP, 1=AFTER_POWERUP, 2=BEFORE_SHUTDOWN, 3=AFTER_SHUTDOWN)
//   TLV 0x10: u32 evt_driven (0=FORCED, 1=GRACEFUL)
// Returns total encoded byte length, or 0 on invalid arguments / insufficient buffer.
static inline uint32_t encodeQmiSsctlSubsysEventReq(uint16_t txnId,
                                                    const char *subsysName,
                                                    uint32_t event,
                                                    uint32_t driven,
                                                    uint8_t *out,
                                                    uint32_t outCap) {
    if (!txnId || !subsysName || !subsysName[0] || !out) return 0u;
    if (event > kSsctlAfterShutdown || driven > kSsctlDrivenGraceful) return 0u;
    uint32_t nameLen = 0u;
    while (subsysName[nameLen] != '\0' && nameLen < kSsctlSubsysNameMax) nameLen++;
    const uint32_t tlv1Payload = 1u + nameLen;
    const uint32_t bodyLen = (3u + tlv1Payload) + (3u + 4u) + (3u + 4u);
    const uint32_t totalLen = 7u + bodyLen;
    if (totalLen > outCap) return 0u;

    out[0] = kQmiCtrlReq;
    wrLe16(out + 1u, txnId);
    wrLe16(out + 3u, kQmiSsctlSubsysEventReq);
    wrLe16(out + 5u, static_cast<uint16_t>(bodyLen));

    uint32_t pos = 7u;
    out[pos++] = 0x01u;
    wrLe16(out + pos, static_cast<uint16_t>(tlv1Payload)); pos += 2u;
    out[pos++] = static_cast<uint8_t>(nameLen);
    memcpy(out + pos, subsysName, nameLen); pos += nameLen;

    out[pos++] = 0x02u;
    wrLe16(out + pos, 4u); pos += 2u;
    wrLe32(out + pos, event); pos += 4u;

    out[pos++] = 0x10u;
    wrLe16(out + pos, 4u); pos += 2u;
    wrLe32(out + pos, driven); pos += 4u;
    return pos;
}

// Decodes standard QMI response TLV 0x02 (`qmi_response_type_v01`: u16 result, u16 error).
static inline bool decodeQmiRespResult(const uint8_t *data,
                                       uint32_t len,
                                       uint16_t expectedMsgId,
                                       uint16_t *outTxnId,
                                       uint16_t *outResult,
                                       uint16_t *outErr) {
    if (!data || len < 7u) return false;
    if (data[0] != kQmiCtrlResp) return false;
    const uint16_t txnId = rdLe16(data + 1u);
    const uint16_t msgId = rdLe16(data + 3u);
    const uint16_t bodyLen = rdLe16(data + 5u);
    if (msgId != expectedMsgId || 7u + static_cast<uint32_t>(bodyLen) > len) return false;
    uint32_t pos = 7u;
    const uint32_t end = 7u + static_cast<uint32_t>(bodyLen);
    while (pos + 3u <= end) {
        const uint8_t t = data[pos];
        const uint16_t tl = rdLe16(data + pos + 1u);
        pos += 3u;
        if (pos + tl > end) return false;
        if (t == 0x02u && tl == 4u) {
            if (outTxnId)  *outTxnId  = txnId;
            if (outResult) *outResult = rdLe16(data + pos);
            if (outErr)    *outErr    = rdLe16(data + pos + 2u);
            return true;
        }
        pos += tl;
    }
    return false;
}

// The word for the log about a restart message to the ADSP. An answer can still carry an error.
static inline const char *ssctlEventVerdict(bool answered, uint16_t result, uint16_t err) {
    return !answered ? "no answer" : (result == 0u && err == 0u) ? "OK" : "REFUSED";
}

} // namespace opd2515_rproc
