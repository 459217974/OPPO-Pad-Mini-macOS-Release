// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): PMIC-GLINK Battery IOPMPowerSource.
//
// Connects to SOCCP GLINK channel "PMIC_RTR_SOCCP_APPS" (verified from capture/live.dts),
// queries Qualcomm PMIC-GLINK BATTMGR (owner 32778 = 0x800a), turns charging off and on for the
// charge limit, end of charge, recharge and temperature (prop 70), lowers the voltage limit when the
// battery goes above it (prop 104), sends the settings other drivers ask for, and publishes native
// macOS MenuBar battery percentage, charging status, voltage, current, temperature, and adapter details.
// Keeps the age of each value for the charging thread and gives the charger's input back when that thread hangs.
//
// Build rule: compiled with __mod_init_func stripped; static init runs via preModLoad/postModLoad.
#ifndef OPD2515_BATTERY_POLL_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <string.h>

#include "Opd2515Rproc.h"
#include "Opd2515PowerProto.h"
#include "Opd2515AuxProto.h"
#include "Opd2515FastChgProto.h"
#include "Opd2515BatteryPack.h"
#include "Opd2515BatteryWatch.h"
#include "Opd2515ChargeRules.h"
#include "Opd2515WakeSource.h"

extern "C" {
#include "Opd2515FastChg.h"
#include "Opd2515Usb.h"
#include <pexpert/pexpert.h>
void sm8845_usbcon_printf(const char *fmt, ...);
void opd2515_thermal_battery_off(int32_t batCentiC);
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void opd2515_battery_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515Battery.cpp");
}

extern kmod_info_t g_kernel_kmod_info;
#endif

namespace {

constexpr uint32_t kBattmgrOwner    = 32778u; // 0x800a
constexpr uint32_t kTypeRequest     = 1u;
constexpr uint32_t kOpNotifyReq     = 0x04u;
constexpr uint32_t kOpNotification  = 0x07u;
constexpr uint32_t kOpBattGet       = 0x30u;
constexpr uint32_t kOpUsbGet        = 0x32u;
constexpr uint32_t kOpSoccpSet      = 0x300u; // Verified from oplus_chg_v2.ko (prop=5: 0=SUSPEND, -1=UNSUSPEND)
constexpr uint32_t kOpSoccpGet      = 0x301u; // Verified from oplus_chg_v2.ko battery_chg_probe

constexpr uint32_t kRingSlots       = 16u;
constexpr uint32_t kMaxMsg          = OPD2515_GLINK_MAX_MSG;
constexpr uint32_t kReqTimeoutMs    = 1500u;
constexpr uint32_t kMaxSendRetries  = 8u;
constexpr uint32_t kQuietSendRetries = 3u; // 50 + 100 ms: within the time the system stays up for a notification
constexpr uint32_t kRefreshMs       = 5000u;
constexpr uint32_t kFastRefreshMs   = 500u;  // while a session over the charge pumps goes by what the battery says
constexpr uint32_t kFastFullEvery   = 10u;   // every so many of them all values are asked for, as every 5 s otherwise
#ifndef OPD2515_BATTERY_POLL_HOST_TEST
constexpr uint32_t kOpNotifyOff     = 0x05u; // the battery service's reports off; 0x04 asks for them again (Qualcomm battery charger protocol)
constexpr uint32_t kMaxGlinkOwners  = 4u;

static uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

// Runs on while the system sleeps.
static uint64_t sleepClockMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000000ULL;
}

// Publish at workloop callback boundaries. Sysctl readers never enter
// the workloop or read a partially advanced cursor/timer pair.
struct PollSnapshot {
    uint32_t up, cycles, cursor, inFlight, retryPending, scanning;
    uint32_t rxOk, rxErr, timeouts, sendErr, sendDrop;
    int32_t lastSendRc;
    uint32_t lastSendOp, lastSendProp;
    uint64_t lastProgressMs, lastFinishMs;
    uint32_t refreshFire, reqArm, reqFire, rxMismatch, recoverStall, chanDownCnt, chanUpCnt;
};
static PollSnapshot gPollSnapshot = {};
static uint32_t timerAddErr = 0, rxDrop = 0;

struct PmicGlinkOwnerSlot {
    uint32_t            owner;
    OpdPmicGlinkStateCb onState;
    OpdPmicGlinkRxCb    onRx;
    void               *ctx;
};

static PmicGlinkOwnerSlot gGlinkOwners[kMaxGlinkOwners] = {};
static volatile uint32_t  gGlinkOwnerLock = 0u;

static inline void glinkOwnerLock() {
    while (__atomic_exchange_n(&gGlinkOwnerLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void glinkOwnerUnlock() {
    __atomic_store_n(&gGlinkOwnerLock, 0u, __ATOMIC_RELEASE);
}

static void notifyGlinkOwnersState(int up) {
    PmicGlinkOwnerSlot snap[kMaxGlinkOwners];
    glinkOwnerLock();
    memcpy(snap, gGlinkOwners, sizeof(snap));
    glinkOwnerUnlock();
    for (uint32_t i = 0; i < kMaxGlinkOwners; ++i) {
        if (snap[i].owner != 0u && snap[i].onState) {
            snap[i].onState(snap[i].ctx, up);
        }
    }
}

#endif

// SM8845P (Alor) / OPD2515 PMIC-GLINK BATTMGR property IDs (verified live via `rproc bat scan` on Boot #50)
enum BatProp : uint32_t {
    kPropStatus      = 0,  // 1=charging, 2=discharging, 3=not charging, 4=full
    kPropPresent     = 2,
    kPropCapacity    = 4,  // hundredths of a percent (e.g. 5239 -> 52.39%)
    kPropVoltNow     = 7,  // uV (e.g. 3915000 -> 3915 mV)
    kPropCurrNow     = 9,  // uA (discharge positive, e.g. 109000 -> -109 mA in macOS)
    kPropTemp        = 12, // hundredths of a degree C (e.g. 3300 -> 33.00 C)
    kPropCharge      = 14, // uAh remaining (e.g. 1833650 -> 1833 mAh)
    kPropCycles      = 15, // cycle count
    kPropFullDesign  = 16, // uAh design (e.g. 8152000 -> 8152 mAh)
    kPropFull        = 17, // uAh full (e.g. 3500000 -> 3500 mAh)
};

enum UsbProp : uint32_t {
    kUsbOnline       = 0,
    kUsbVoltNow      = 1,  // uV
    kUsbCurrNow      = 3,  // uA
    kUsbType         = 6,
};

struct QuerySpec {
    uint32_t op;
    uint32_t prop;
};

constexpr QuerySpec kPollList[] = {
    { kOpBattGet, kPropStatus },     // [0]
    { kOpBattGet, kPropPresent },    // [1]
    { kOpBattGet, kPropCapacity },   // [2]
    { kOpBattGet, kPropVoltNow },    // [3]
    { kOpBattGet, kPropCurrNow },    // [4]
    { kOpBattGet, kPropTemp },       // [5]
    { kOpBattGet, kPropCharge },     // [6]
    { kOpBattGet, kPropCycles },     // [7]
    { kOpBattGet, kPropFullDesign }, // [8]
    { kOpBattGet, kPropFull },       // [9]
    { kOpUsbGet,  kUsbOnline },      // [10]
    { kOpUsbGet,  kUsbVoltNow },     // [11]
    { kOpUsbGet,  kUsbCurrNow },     // [12]
    { kOpUsbGet,  kUsbType },        // [13]
};
constexpr unsigned kPollCount = sizeof(kPollList) / sizeof(kPollList[0]);
constexpr unsigned kPollOnline = 10u;
constexpr unsigned kPollBatteryEnd = 6u; // status..temperature: what the charge switch needs, with the input current
constexpr unsigned kPollInputMa = 12u;
constexpr uint32_t kPollFast = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << kPollOnline) | (1u << 11);
constexpr uint32_t kPollAll  = (1u << kPollCount) - 1u;
constexpr uint32_t kPropOemTemp = 67u; // SOCCP: the battery's temperature as the stock driver reads it (oplus_sm8350_get_batt_temp), 0.01 C
constexpr uint32_t kInputLimitAgeMs = 90000u; // two looks asleep are 30 s apart

static inline uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

} // namespace

#ifndef OPD2515_BATTERY_POLL_HOST_TEST
// powerd reads the battery per pack and per bank and finds both by class name. This battery is one pack with one bank.
// Layout after yzddmr6/onepluspad-2pro-macos, drivers/soc/power/PowerSource.cpp (Copyright (c) 2026 yzddMr6 and contributors;
// parts Copyright (c) 2026 Leo Zhang; BSD-2-Clause-Patent).
class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)
class AppleSmartBatteryBank : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryBank)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService)

class Opd2515Battery : public IOPMPowerSource {
    OSDeclareDefaultStructors(Opd2515Battery)

    IOWorkLoop *wl = nullptr;
    IOTimerEventSource *reqTimer = nullptr;
    IOTimerEventSource *refreshTimer = nullptr;
    IOTimerEventSource *suspTimer = nullptr;
    IOInterruptEventSource *inbox = nullptr;
    IOSimpleLock *ringLock = nullptr;

    struct { uint32_t len; uint8_t data[kMaxMsg]; } ring[kRingSlots];
    uint8_t rxScratch[kMaxMsg];
    uint32_t ringHead = 0, ringCount = 0;

    OpdGlinkHandle *chan = nullptr;
    volatile uint32_t refreshReq = 0, probeSuspReq = 0, probeOutSuspReq = 0;
    volatile uint32_t chgSuspReqSec = 0, chgResumeReq = 0, chgSuspActive = 0;
    // kern.opd2515.sleep_battery_mute: the reports wanted off, what went out (on the work loop only), and the firmware's replies
    // to the requests that switch them off and on.
    volatile uint32_t reportsOffWant = 0, reportsOffAcks = 0, reportsOnAcks = 0;
    opd2515_wake::ReportsLink reportsLink = {};
    opd2515_charge::InputAsk input = {};
    volatile uint32_t inputOff = 0;   // the firmware has confirmed that the charger's input is off
    volatile uint32_t chgLimitSetReq = 0, chgLimitReqEn = 0, chgLimitReqPct = 80u, chgLimitPaused = 0, chgHeld = 0;
    volatile uint32_t oemGetReq = 0, oemGetProp = 0, oemGetPendingProp = 0xffffffffu;
    volatile uint32_t oemGetSeq = 0, oemSetSeq = 0, pdoSeq = 0;
    volatile uint32_t oemSetWant = opd2515_fastchg::kNoSetProp; // the charging thread waits for the answer to this setting
    volatile int32_t  lastSoccpSetRes = -1;
    volatile uint32_t lastSoccpSetLen = 0;
    struct OemSetItem { uint32_t prop; int32_t val; };
    static constexpr uint32_t kOemSetQCap = 8u;
    OemSetItem oemSetQ[kOemSetQCap];
    uint32_t oemSetHead = 0, oemSetCount = 0;
    volatile uint32_t pdoReq = 0;
    uint32_t pdoCache[opd2515_fastchg::kPpsMaxPdos];
    uint32_t pdoCount = 0, pdoVmax = 0, pdoImax = 0, pdoValid = 0;
    volatile uint32_t lastSoccpProp = 0xffffffffu;
    volatile int32_t  lastSoccpVal = 0, lastSoccpRes = -1;
    int32_t  oemTempCentiC = 0;
    volatile uint32_t pumpsOn = 0; // the charge pumps run, the thermistor reads less
    opd2515_watch::TempWatch tempWatch = {};
    int32_t  watchCentiC = 0;
    opd2515_watch::HotOff hotOff = {};
    opd2515_fastchg::HandBack handBack = {};
    volatile uint32_t fcActive = 0, fcVbusMv = 0, fcIbusMa = 0;
    opd2515_aux::ChargeLimitState chgLimit = {};
    opd2515_aux::ShownSoc shownSoc = {};
    int32_t  inputLimitUa = 0;
    uint64_t inputLimitMs = 0; // 0 = not known
    bool     inputLimitAsked = false, fvAsked = false;
#else
struct Opd2515Battery : BatteryPollFixture {
#endif
    volatile uint32_t chanUp = 0, chanChanged = 0;
    volatile uint32_t scanReq = 0;
    bool wasUp = false;
    bool published = false;

    // Poll state
    bool inFlight = false;
    bool retryPending = false;
    uint32_t retryCount = 0;
    uint64_t reqStartMs = 0;
    uint32_t cursor = kPollCount;
    int32_t vals[kPollCount];
    volatile uint32_t asleep = 0, onlineSeq = 0, onlineAsks = 0; // answers about a charger, and the questions that went out
    uint32_t validMask = 0;
    uint64_t seenMs[kPollCount + 1u] = {}; // when each value was last read since the channel came up, 0 = never; the last one: property 67
    uint64_t readAt[kPollCount + 1u] = {}; // the same by the clock that runs on in sleep: how old a value is
    volatile uint32_t oemTempValid = 0;
    bool watchTempOk = false;
    volatile uint32_t fastPoll = 0;
    volatile uint32_t hotPoll = 0;  // the battery is 60 C or hotter: opd2515_watch::hotOffStep()
    uint32_t fastCycles = 0, cycleMask = kPollAll;
    bool sleepCheck = false; // asleep: a present charger is followed by the battery questions
    opd2515_aux::ChargeSwitchState chgSw = {};
    opd2515_power::BatteryTimeEstimator timeEst = {};

    // Diagnostic scan state (`rproc bat scan`)
    bool scanning = false;
    uint32_t scanOp = kOpBattGet;
    uint32_t scanProp = 0;

    uint32_t rxOthers = 0, rxAnswers = 0, lastNotif = 0;
    uint32_t rxTotal = 0, rxOk = 0, rxErr = 0, rxNotif = 0, timeouts = 0, cycles = 0;
    uint32_t sendErr = 0, sendDrop = 0, lastSendOp = 0, lastSendProp = 0;
    int32_t lastSendRc = 0;
    uint32_t reqArm = 0, reqFire = 0, refreshFire = 0, rxMismatch = 0, recoverStall = 0;
    uint32_t chanUpCnt = 0, chanDownCnt = 0;
    uint64_t lastProgressMs = 0, lastFinishMs = 0;

#ifndef OPD2515_BATTERY_POLL_HOST_TEST
    void publishPollSnapshot() const {
        glinkOwnerLock();
        gPollSnapshot = {wasUp, cycles, cursor, inFlight, retryPending, scanning,
                         rxOk, rxErr, timeouts, sendErr, sendDrop, lastSendRc, lastSendOp,
                         lastSendProp, lastProgressMs, lastFinishMs, refreshFire, reqArm,
                         reqFire, rxMismatch, recoverStall, chanDownCnt, chanUpCnt};
        glinkOwnerUnlock();
    }

#endif
    static void onState(void *ctx, int up) {
        auto *self = static_cast<Opd2515Battery *>(ctx);
        __atomic_store_n(&self->chanUp, up ? 1u : 0u, __ATOMIC_RELEASE);
        // Preserve a DOWN even if UP arrives before the workloop drains the inbox.
        __atomic_fetch_or(&self->chanChanged, up ? 1u : 2u, __ATOMIC_RELEASE);
        if (self->inbox) self->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void processPollRequests() {
        if (const uint32_t changes = __atomic_exchange_n(&chanChanged, 0u, __ATOMIC_ACQ_REL)) {
            if (changes & 2u) setChannelUp(false);
            setChannelUp(__atomic_load_n(&chanUp, __ATOMIC_ACQUIRE) != 0u);
        }
        if (__atomic_exchange_n(&scanReq, 0u, __ATOMIC_ACQ_REL)) startScan();
    }

#ifndef OPD2515_BATTERY_POLL_HOST_TEST
    static void onReceive(void *ctx, const uint8_t *data, uint32_t len) {
        auto *self = static_cast<Opd2515Battery *>(ctx);
        if (!self->ringLock) return;
        IOSimpleLockLock(self->ringLock);
        if (self->ringCount < kRingSlots && len <= kMaxMsg) {
            auto &s = self->ring[(self->ringHead + self->ringCount) % kRingSlots];
            memcpy(s.data, data, len);
            s.len = len;
            self->ringCount++;
        } else {
            __atomic_fetch_add(&rxDrop, 1u, __ATOMIC_RELAXED);
        }
        IOSimpleLockUnlock(self->ringLock);
        if (self->inbox) self->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    static void onInbox(OSObject *owner, IOInterruptEventSource *, int) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) {
            self->processInbox();
            self->publishPollSnapshot();
        }
    }

    static void onReqTimeout(OSObject *owner, IOTimerEventSource *) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) {
            self->handleTimeout();
            self->publishPollSnapshot();
        }
    }

    static void onRefresh(OSObject *owner, IOTimerEventSource *) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) {
            self->refreshFire++;
            self->pumpReportsOff(true);
            if (self->scanning) self->recoverOverdueRequest();
            else if (!self->quiet()) self->beginCycle();
            self->publishPollSnapshot();
            self->watchChargingThread();
            if (self->input.leaving && nowMs() - self->input.at >= opd2515_charge::kInputAgainMs) self->sendChgSuspendVal(-1, "not-confirmed");
            const uint32_t period = self->fast() || self->handBack.due ? kFastRefreshMs :
                                    __atomic_load_n(&self->chgSuspActive, __ATOMIC_ACQUIRE) ? 2000u : kRefreshMs;
            self->refreshTimer->setTimeoutMS(period);
        }
    }

    static void onSuspTimeout(OSObject *owner, IOTimerEventSource *) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) {
            self->sendChgSuspendVal(-1, "auto-timeout");
        }
    }

    bool guards() const { return opd2515_fastchg_switch_get(kOpdChargeGuards) != 0u; }
    void publishInput() {
        __atomic_store_n(&inputOff, opd2515_charge::inputIsOff(input) ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&chgSuspActive, input.held ? 1u : 0u, __ATOMIC_RELEASE);
    }

    void sendChgSuspendVal(int32_t val, const char *reason) {
        if (!wasUp || !chan) {
            if (val != 0 && guards()) opd2515_charge::inputRelease(input, true); // said once the channel is there again
            return;
        }
        uint8_t pkt[24] = {};
        opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_power::kSoccpPropInputSuspend, val);
        const int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        opd2515_charge::inputSaid(input, val, rc == 0, nowMs());
        if (val == 0) opd2515_charge::inputHold(input, rc == 0);
        else opd2515_charge::inputRelease(input, guards());
        publishInput();
        const uint32_t active = input.held ? 1u : 0u;
        if (val != 0 && suspTimer) suspTimer->cancelTimeout();
        if (refreshTimer) refreshTimer->setTimeoutMS(active ? 2000u : kRefreshMs);
        sm8845_usbcon_printf("\r\n[bat] INPUT_SUSPEND %s (op=0x300 prop=5 val=%d reason=%s) send_rc=%d\r\n",
                             (val == 0) ? "ON" : "OFF", val, reason, rc);
    }

    void sendOemSet(uint32_t prop, int32_t val) {
        uint8_t pkt[24] = {};
        opd2515_fastchg::buildSoccpPropSetPkt(pkt, prop, val);
        const int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        if (prop != opd2515_power::kSoccpPropInputSuspend) return;
        opd2515_charge::inputSaid(input, val, rc == 0, nowMs());
        publishInput();
    }

    // A short answer names no property: it is for the input unless somebody waits for another one.
    void onInputAnswer(uint32_t prop, int32_t res, uint32_t len) {
        const uint32_t want = __atomic_load_n(&oemSetWant, __ATOMIC_ACQUIRE);
        const bool other = chgSw.writing || fvAsked || (want != opd2515_fastchg::kNoSetProp && want != opd2515_power::kSoccpPropInputSuspend);
        if (len >= 24u ? prop != opd2515_power::kSoccpPropInputSuspend : other) return;
        opd2515_charge::inputAnswered(input, res);
        publishInput();
    }

    // The charging thread has the charger's input off and shows no sign of life: nobody but this loop can give the input back.
    __attribute__((noinline))
    void watchChargingThread() {
        if (const uint32_t what = opd2515_fastchg_watch()) {
            handBack = {};
            handBack.due = true;
            handBack.raised = what > 1u;
            setFastChgInfo(0u, 0u, 0u);
            __atomic_store_n(&pumpsOn, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&fastPoll, 0u, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[bat] the charging thread hangs: ordinary charging, no fast charging until a restart\r\n");
        }
        if (!handBack.due || !wasUp || !chan) return;
        const auto step = opd2515_fastchg::handBackStep(handBack, vals[11] / 1000, seenMs[11], nowMs());
        if (step == opd2515_fastchg::kHandBackTell) {
            sendOemSet(opd2515_fastchg::kPropCpWorkStart, 0);
            if (handBack.raised) sendOemSet(opd2515_fastchg::kPropFixedPdMv, 5000);
        } else if (step == opd2515_fastchg::kHandBackInput && __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) == 0u) {
            sendChgSuspendVal(-1, "thread-hangs");
        }
    }

    // A new reading of one of the two temperature properties.
    void watchTemp() {
        int32_t raw = 0;
        watchTempOk = opd2515_watch::tempHotter(seenMs[5] != 0u, vals[5], seenMs[kPollCount] != 0u, oemTempCentiC, &raw) &&
                      opd2515_watch::tempWatchStep(tempWatch, raw, __atomic_load_n(&pumpsOn, __ATOMIC_ACQUIRE) != 0u, nowMs(), &watchCentiC);
        // How old a reading is counts the time asleep: readAt and sleepClockMs() run on while the system sleeps
        int32_t hot = 0;
        const opd2515_watch::HotStep step =
            opd2515_watch::hotOffRead(hotOff, vals[5], readAt[5], oemTempCentiC, readAt[kPollCount], sleepClockMs(), &hot);
        const uint32_t near = step != opd2515_watch::kHotFine ? 1u : 0u;
        if (__atomic_exchange_n(&hotPoll, near, __ATOMIC_ACQ_REL) != near && near != 0u) {
            sm8845_usbcon_printf("\r\n[bat] hot: %d (0.01C), read every 500 ms\r\n", hot);
        }
        if (step == opd2515_watch::kHotPowerOff) opd2515_thermal_battery_off(hot);
    }

    void askOemTemp() {
        if (!wasUp || !chan) return;
        uint8_t pkt[24] = {};
        opd2515_fastchg::buildSoccpPropGetPkt(pkt, kPropOemTemp);
        (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
    }

    // Every write of prop 70 goes through here.
    int sendChargeSwitch(bool on) {
        uint8_t pkt[24] = {};
        opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_aux::kSoccpPropOutputSuspend, on ? 1 : 0);
        return opd2515_glink_send(chan, pkt, sizeof(pkt));
    }

    __attribute__((noinline))
    void runChargeSwitch(opd2515_aux::ChargeSwitchAction act) {
        if (act == opd2515_aux::kSwitchNone) return;
        if (!wasUp || !chan) {
            opd2515_aux::chargeSwitchSendFailed(chgSw);
            return;
        }
        int rc;
        if (act == opd2515_aux::kSwitchRead) {
            uint8_t pkt[24] = {};
            opd2515_fastchg::buildSoccpPropGetPkt(pkt, opd2515_aux::kSoccpPropOutputSuspend);
            rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        } else {
            const bool on = act == opd2515_aux::kSwitchOn;
            rc = sendChargeSwitch(on);
            sm8845_usbcon_printf("\r\n[bat] CHARGE_LIMIT OUTPUT_SUSPEND %s (op=0x300 prop=70 val=%u reason=%s) send_rc=%d\r\n",
                                 on ? "RESUMED" : "PAUSED", on ? 1u : 0u,
                                 on ? (chgSw.askOn ? "turn-on" : "limit-resume")
                                    : (chgSw.stop == opd2515_aux::kStopFull ? "full" :
                                       chgSw.stop == opd2515_aux::kStopOver ? "over-voltage" : chgSw.tempStop ? "temperature" : "limit-pause"), rc);
        }
        if (rc != 0) opd2515_aux::chargeSwitchSendFailed(chgSw);
    }

    // Every write of prop 104 goes through here, those of the fast charging driver too.
    int sendChargeVoltage() {
        uint8_t pkt[24] = {};
        const int32_t mv = opd2515_aux::chargeSwitchFvMv(chgSw);
        opd2515_fastchg::buildSoccpPropSetPkt(pkt, opd2515_aux::kSoccpPropFvMv, mv);
        const int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        chgSw.fvSentMv = rc == 0 ? mv : 0;
        return rc;
    }

    // The adapter-limited input current. The answer is used at the next look.
    __attribute__((noinline))
    void askInputLimit() {
        uint8_t pkt[24] = {};
        opd2515_fastchg::buildSoccpPropGetPkt(pkt, opd2515_power::kSoccpPropInputSuspend);
        inputLimitAsked = opd2515_glink_send(chan, pkt, sizeof(pkt)) == 0;
    }

    __attribute__((noinline))
    void evalChargeSwitch() {
        const uint32_t need = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
        const bool ownBus = opd2515_usb_is_own_bus() != 0;
        opd2515_aux::ChargeSwitchInput in = {};
        in.onlineValid    = ownBus || ((validMask >> kPollOnline) & 1u) != 0u;
        in.online         = !ownBus && in.onlineValid && vals[kPollOnline] != 0;
        in.tempValid      = ((validMask >> 5) & 1u) != 0u && vals[5] > -2000 && vals[5] < 8000;
        in.valid          = (validMask & need) == need && in.tempValid;
        in.asleep         = __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) != 0u;
        in.status         = vals[0];
        in.socPct         = static_cast<uint32_t>((vals[2] > 100) ? ((vals[2] + 50) / 100) : vals[2]);
        in.vbatMv         = vals[3] / 1000;
        in.ibatMa         = -vals[4] / 1000;
        in.tempCentiC     = vals[5];
        const uint64_t now = sleepClockMs();
        if (in.onlineValid && !in.online) inputLimitMs = 0;
        in.inputValid     = ((validMask >> kPollInputMa) & 1u) != 0u;
        in.inputMa        = vals[kPollInputMa] / 1000;
        in.inputLimitMa   = inputLimitMs != 0 && now - inputLimitMs < kInputLimitAgeMs ? inputLimitUa / 1000 : 0;
        in.port           = ((validMask >> 13) & 1u) != 0u ? vals[13] : 0;
        in.limitPaused    = chgLimit.paused;
        in.inputSuspended = __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) != 0u;
        // The fixed 9/12 V mode reports no bus voltage of its own: the main charger does the work there, as at 5 V.
        in.fastCharging   = __atomic_load_n(&fcActive, __ATOMIC_ACQUIRE) != 0u && __atomic_load_n(&fcVbusMv, __ATOMIC_ACQUIRE) != 0u;
        const auto stop = chgSw.stop;
        const bool tempStop = chgSw.tempStop;
        const int32_t trim = chgSw.fvTrimMv;
        const uint8_t odd = chgSw.oddResends;
        const auto act = opd2515_aux::chargeSwitchEval(chgSw, in, now);
        if (chgSw.oddResends != odd) {
            sm8845_usbcon_printf("\r\n[bat] charging off was confirmed, yet the battery takes %dmA: writing it again (#%u)\r\n", in.ibatMa,
                                 chgSw.oddResends);
        }
        __atomic_store_n(&chgLimitPaused, chgLimit.paused ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&chgHeld, chgSw.hold ? 1u : 0u, __ATOMIC_RELEASE);
        if (chgSw.stop != stop || chgSw.fvTrimMv != trim) {
            opd2515_fastchg_log_charge_end(chgSw.stop, chgSw.fvTrimMv, opd2515_aux::chargeSwitchFvMv(chgSw), in.vbatMv, in.ibatMa,
                                           in.inputMa, in.inputLimitMa, in.tempCentiC, in.socPct, in.asleep ? 1u : 0u);
        }
        if (chgSw.tempStop != tempStop) {
            sm8845_usbcon_printf("\r\n[bat] temperature stop %s: temp=%d (0.01C) valid=%u asleep=%u\r\n",
                                 chgSw.tempStop ? "ON" : "OFF", in.tempCentiC, in.tempValid ? 1u : 0u, in.asleep ? 1u : 0u);
        }
        runChargeSwitch(act);
        if (!wasUp || !chan) return;
        if (opd2515_aux::chargeSwitchFvDue(chgSw, in.fastCharging, now)) fvAsked = sendChargeVoltage() == 0;
        if (chgSw.high && !chgSw.hold) askInputLimit();
    }

    __attribute__((noinline))
    void onChargeSwitchRead(int32_t val, int32_t res) {
        const uint8_t before = chgSw.resumes;
        const bool plug = !chgSw.plugChecked;
        const auto act = opd2515_aux::chargeSwitchOnReadReply(chgSw, val, res, sleepClockMs());
        if (chgSw.resumes != before) {
            sm8845_usbcon_printf("\r\n[bat] recharge (%s): vbat=%dmV soc=%d%% temp=%d (0.01C) prop70=%d -> 1 try=%u asleep=%u\r\n",
                                 plug ? "plugged in" : "low", vals[3] / 1000, (vals[2] > 100) ? ((vals[2] + 50) / 100) : vals[2], vals[5], val,
                                 chgSw.resumes, __atomic_load_n(&asleep, __ATOMIC_ACQUIRE));
        }
        runChargeSwitch(act);
    }

    void evalChargeLimitLocked(bool validSoc, bool ext, uint32_t socPct) {
        (void)opd2515_aux::chargeLimitEval(
            chgLimit, validSoc, ext, socPct,
            __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) != 0u);
        evalChargeSwitch();
    }

#endif

    void sendPropGet(uint32_t op, uint32_t prop) {
        uint8_t pkt[24];
        put32(pkt + 0,  kBattmgrOwner);
        put32(pkt + 4,  kTypeRequest);
        put32(pkt + 8,  op);
        put32(pkt + 12, 0u); // battery 0
        put32(pkt + 16, prop);
        put32(pkt + 20, 0u);
        const int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        reqStartMs = nowMs();
        if (rc == 0) {
            if (!scanning && cursor == kPollOnline) __atomic_add_fetch(&onlineAsks, 1u, __ATOMIC_RELEASE);
            inFlight = true;
            retryPending = false;
            retryCount = 0;
            reqArm++;
            reqTimer->setTimeoutMS(kReqTimeoutMs);
            return;
        }

        // Nothing went on the wire. Preserve the last sample, especially
        // SOC and USB-online used by the charge-limit pause latch.
        sendErr++;
        lastSendRc = rc;
        lastSendOp = op;
        lastSendProp = prop;
        inFlight = false;
        retryPending = true;
        if (++retryCount < (quiet() ? kQuietSendRetries : kMaxSendRetries)) {
            reqTimer->setTimeoutMS(50u << (retryCount < 4u ? retryCount - 1u : 3u));
            return;
        }
        sendDrop++;
        retryCount = 0;
        if (scanning) {
            scanProp++;
        } else if (quiet() || stepCursor() == kPollCount) {
            cursor = kPollCount;
            retryPending = false;
            return; // leave the cached sample untouched until the next cycle
        }
        reqTimer->setTimeoutMS(200u); // advance asynchronously even on a full queue
    }

    int sendEnableNotif() {
        uint8_t pkt[28];
        put32(pkt + 0,  kBattmgrOwner);
        put32(pkt + 4,  kTypeRequest);
        put32(pkt + 8,  kOpNotifyReq);
        put32(pkt + 12, 0u);
        put32(pkt + 16, 0u);
        put32(pkt + 20, 1u);
        put32(pkt + 24, 100u);
        return opd2515_glink_send(chan, pkt, sizeof(pkt));
    }

    // The charging firmware reports a change about every 30 s. While the system sleeps only a new charger matters, and every
    // further question keeps that processor, and with it the memory, awake longer. The charge limit needs all values.
    bool quiet() const {
        return __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) != 0u && !(chgLimit.enabled && vals[kPollOnline] != 0);
    }

    bool fast() const {
        return (__atomic_load_n(&fastPoll, __ATOMIC_ACQUIRE) | __atomic_load_n(&hotPoll, __ATOMIC_ACQUIRE)) != 0u &&
               __atomic_load_n(&asleep, __ATOMIC_ACQUIRE) == 0u;
    }

    // To the next question of this cycle.
    uint32_t stepCursor() {
        do ++cursor; while (cursor < kPollCount && ((cycleMask >> cursor) & 1u) == 0u);
        return cursor;
    }

    void resetPoll() {
        reqTimer->cancelTimeout();
        inFlight = retryPending = scanning = sleepCheck = false;
        cursor = kPollCount;
        retryCount = 0;
        reqStartMs = 0;
        timeEst.reset();
    }

    void setChannelUp(bool up) {
        if (up == wasUp) return;
        wasUp = up;
        resetPoll();
        if (up) {
            chanUpCnt++;
            (void)sendEnableNotif();
            beginCycle();
            refreshTimer->setTimeoutMS(kRefreshMs);
        } else {
            chanDownCnt++;
            opd2515_aux::chargeSwitchChannelDown(chgSw);
            opd2515_charge::inputForgotten(input);
            publishInput();
            memset(readAt, 0, sizeof(readAt));
            memset(seenMs, 0, sizeof(seenMs)); // what was read before says nothing about a firmware that has started again
            __atomic_store_n(&oemTempValid, 0u, __ATOMIC_RELEASE);
            watchTempOk = false;
        }
        notifyGlinkOwnersState(up ? 1 : 0);
    }

    void startScan() {
        if (!wasUp) {
            sm8845_usbcon_printf("[bat] PMIC_RTR_SOCCP_APPS not up yet; run `rproc soccp` first\r\n");
            return;
        }
        resetPoll();
        scanning = true;
        scanOp = kOpBattGet;
        scanProp = 0;
        sm8845_usbcon_printf("\r\n[bat] === Read-Only PMIC-GLINK BATTMGR Property Scan ===\r\n");
        pumpNext();
    }

    void recoverOverdueRequest() {
        if (!inFlight && !retryPending) {
            recoverStall++;
            retryCount = 0;
            pumpNext();
        } else if (reqStartMs && nowMs() - reqStartMs >= 3u * kReqTimeoutMs) {
            recoverStall++;
            reqTimer->cancelTimeout();
            handleTimeout();
        }
    }

    void beginCycle() {
        if (!wasUp || scanning) return;
        if (cursor < kPollCount) {
            recoverOverdueRequest();
            if (cursor < kPollCount || !quiet()) return;
        }
        sleepCheck = quiet() && vals[kPollOnline] != 0 && opd2515_aux::chargeSwitchSleepDue(chgSw, sleepClockMs());
        fastCycles = fast() ? fastCycles + 1u : 0u;
        cycleMask = fastCycles % kFastFullEvery != 0u ? kPollFast : kPollAll;
        cursor = quiet() ? kPollOnline : cycleMask == kPollFast ? 2u : 0u;
        pumpNext();
    }

    void pumpNext() {
        if (!wasUp || inFlight || retryPending) return;
        if (scanning) {
            if (scanOp == kOpBattGet && scanProp <= 24u) {
                sendPropGet(kOpBattGet, scanProp);
                return;
            }
            if (scanOp == kOpBattGet) {
                scanOp = kOpUsbGet;
                scanProp = 0;
            }
            if (scanOp == kOpUsbGet && scanProp <= 10u) {
                sendPropGet(kOpUsbGet, scanProp);
                return;
            }
            scanning = false;
            cursor = kPollCount;
            sm8845_usbcon_printf("[bat] === Property Scan Complete ===\r\n");
            beginCycle();
            return;
        }
        // A cycle that was under way when the system went to sleep has one question left at most.
        if (quiet() && !sleepCheck && cursor < kPollCount) cursor = cursor <= kPollOnline ? kPollOnline : kPollCount;
        if (cursor < kPollCount) {
            sendPropGet(kPollList[cursor].op, kPollList[cursor].prop);
        }
    }

    void handleTimeout() {
        reqFire++;
        if (retryPending) {
            retryPending = false;
            pumpNext();
            return;
        }
        if (!inFlight) return;
        inFlight = false;
        timeouts++;
        if (scanning) {
            sm8845_usbcon_printf("[bat]   scan op=0x%02x prop=%2u -> TIMEOUT\r\n", scanOp, scanProp);
            scanProp++;
            pumpNext();
            return;
        }
        if (cursor < kPollCount) {
            validMask &= ~(1u << cursor);
            if (sleepCheck && quiet()) {
                const bool batteryKnown = cursor == kPollInputMa;
                sleepCheck = false;
                cursor = kPollCount;
                if (batteryKnown) evalChargeSwitch();
                return;
            }
            if (stepCursor() >= kPollCount) finishCycle();
            else pumpNext();
        }
    }

    // The online question comes first: the sleep code waits for its answer only briefly after a report.
    // Returns whether the answer at `cursor` was dealt with here.
    bool advanceAsleep() {
        if (!quiet()) return false;
        if (cursor == kPollOnline) {
            if (sleepCheck && vals[kPollOnline] != 0) {
                cursor = 0u;
                pumpNext();
            } else {
                sleepCheck = false;
                cursor = kPollCount;
            }
            return true;
        }
        if (sleepCheck && cursor + 1u == kPollBatteryEnd) {
            cursor = kPollInputMa;
            pumpNext();
            return true;
        }
        if (!sleepCheck || cursor != kPollInputMa) return false;
        sleepCheck = false;
        cursor = kPollCount;
        evalChargeSwitch();
        return true;
    }

    opd2515_power::BatteryTimeEstimate updateAndPublishTimeTelemetry(
        bool present, bool ext, bool charging, bool full, int ma) {
        const auto has = [&](unsigned idx) -> bool { return ((validMask >> idx) & 1u) != 0u; };
        int32_t estPct = 0;
        const bool hasEstPct = opd2515_power::batteryDecodeSocPct(has(2), vals[2], estPct);
        const int32_t curMah = opd2515_power::batteryResolveCurMah(has(6), vals[6], hasEstPct, estPct);
        const int32_t maxMah = opd2515_power::batteryResolveMaxMah(has(9), vals[9], has(8), vals[8]);
        const auto est = timeEst.update(present, ext, charging, full, hasEstPct, estPct,
                                        curMah >= 0, curMah, maxMah > 0, maxMah, has(4), ma);
        setAtWarnLevel(est.atWarnLevel);
        setTimeRemaining(est.timeRemaining);
        setNum("AvgTimeToEmpty", est.avgTimeToEmpty);
        setNum("AvgTimeToFull", est.avgTimeToFull);
        return est;
    }

#ifdef OPD2515_BATTERY_POLL_HOST_TEST
};
#else
    __attribute__((noinline))
    void pumpFastChgReqs() {
        if (!wasUp || !chan) return;
        if (__atomic_exchange_n(&oemGetReq, 0u, __ATOMIC_ACQ_REL)) {
            const uint32_t prop = __atomic_load_n(&oemGetProp, __ATOMIC_ACQUIRE);
            uint8_t pkt[24] = {};
            opd2515_fastchg::buildSoccpPropGetPkt(pkt, prop);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
        }
        for (uint32_t i = 0u; i < kOemSetQCap; ++i) {
            uint32_t prop = 0u;
            int32_t val = 0;
            bool have = false;
            if (ringLock) IOSimpleLockLock(ringLock);
            if (oemSetCount > 0u) {
                prop = oemSetQ[oemSetHead].prop;
                val  = oemSetQ[oemSetHead].val;
                oemSetHead = (oemSetHead + 1u) % kOemSetQCap;
                oemSetCount--;
                have = true;
            }
            if (ringLock) IOSimpleLockUnlock(ringLock);
            if (!have) break;
            if (prop == opd2515_aux::kSoccpPropOutputSuspend) {
                if (val != 0) runChargeSwitch(opd2515_aux::chargeSwitchRequestOn(chgSw, sleepClockMs()));
                continue;
            }
            if (prop == opd2515_aux::kSoccpPropFvMv) {
                chgSw.fvBaseMv = val;
                (void)sendChargeVoltage();
                continue;
            }
            sendOemSet(prop, val);
        }
        if (__atomic_exchange_n(&pdoReq, 0u, __ATOMIC_ACQ_REL)) {
            uint8_t pkt[16] = {};
            opd2515_fastchg::buildPpsReadBufReqPkt(pkt);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
        }
    }

    int sendReportsOff() {
        uint8_t pkt[28] = {};
        put32(pkt + 0, kBattmgrOwner);
        put32(pkt + 4, kTypeRequest);
        put32(pkt + 8, kOpNotifyOff);
        return opd2515_glink_send(chan, pkt, sizeof(pkt));
    }

    // At each pass of the inbox and of the refresh timer (timer), see opd2515_wake::ReportsLink.
    void pumpReportsOff(bool timer) {
        using Link = opd2515_wake::ReportsLink;
        const uint32_t acks = __atomic_load_n(&reportsOnAcks, __ATOMIC_ACQUIRE);
        const Link::Act a = reportsLink.next(__atomic_load_n(&reportsOffWant, __ATOMIC_ACQUIRE) != 0u, wasUp && chan, chanUpCnt,
                                             acks, timer);
        if (a == Link::kNone) return;
        if (a == Link::kGiveUp) {
            sm8845_usbcon_printf("[bat] reports on: no reply to %u requests (op 0x04); replies since boot=%u\r\n", opd2515_wake::kOnTries, acks);
            return;
        }
        const bool sent = (a == Link::kSendOff ? sendReportsOff() : sendEnableNotif()) >= 0;
        if (reportsLink.done(a, sent, chanUpCnt, acks)) opd2515_usb_on_battmgr_reports_back();
    }

    void processInbox() {
        pumpReportsOff(false);
        pumpFastChgReqs();
        processPollRequests();
        if (__atomic_exchange_n(&refreshReq, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp && !scanning && !inFlight) beginCycle();
            if (fast()) refreshTimer->setTimeoutMS(kFastRefreshMs);
        }
        if (__atomic_exchange_n(&probeSuspReq, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp) {
                uint8_t pkt[20] = {};
                put32(pkt + 0,  kBattmgrOwner);
                put32(pkt + 4,  kTypeRequest);
                put32(pkt + 8,  kOpSoccpGet);
                put32(pkt + 12, 0u); // battery_id = 0
                put32(pkt + 16, 5u); // INPUT_SUSPEND prop = 5 (strictly read-only GET)
                int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
                sm8845_usbcon_printf("[bat] RO probe op=0x301 prop=5 (INPUT_SUSPEND GET) -> send rc=%d\r\n", rc);
            }
        }
        if (__atomic_exchange_n(&probeOutSuspReq, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp) {
                uint8_t pkt[24] = {};
                put32(pkt + 0,  kBattmgrOwner);
                put32(pkt + 4,  kTypeRequest);
                put32(pkt + 8,  kOpSoccpGet);
                put32(pkt + 12, 0u);
                put32(pkt + 16, 70u); // OUTPUT_SUSPEND prop = 70 (0x46, strictly RO GET)
                put32(pkt + 20, 0u);
                int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
                sm8845_usbcon_printf("\r\n[bat] RO probe op=0x301 prop=70 (OUTPUT_SUSPEND GET) -> send rc=%d\r\n", rc);
            }
        }
        if (__atomic_exchange_n(&chgResumeReq, 0u, __ATOMIC_ACQ_REL)) {
            sendChgSuspendVal(-1, "cmd-resume");
        }
        if (__atomic_exchange_n(&chgLimitSetReq, 0u, __ATOMIC_ACQ_REL)) {
            const bool en = __atomic_load_n(&chgLimitReqEn, __ATOMIC_ACQUIRE) != 0u;
            uint32_t pct = __atomic_load_n(&chgLimitReqPct, __ATOMIC_ACQUIRE);
            if (pct < opd2515_aux::kChgLimitMinPct) pct = opd2515_aux::kChgLimitMinPct;
            if (pct > opd2515_aux::kChgLimitMaxPct) pct = opd2515_aux::kChgLimitMaxPct;
            chgLimit.enabled = en;
            chgLimit.limitPct = static_cast<uint8_t>(pct);
            Opd2515BatteryTelemetry t = {};
            getTelemetry(&t);
            const bool hasSoc = ((validMask >> 2) & 1u) != 0u;
            evalChargeLimitLocked(hasSoc, t.usbOnline != 0u, t.socPct);
            sm8845_usbcon_printf("\r\n[bat] limit set: en=%u cap=%u%% paused=%u soc=%u%% usb=%u\r\n",
                                 chgLimit.enabled ? 1u : 0u, chgLimit.limitPct,
                                 chgLimit.paused ? 1u : 0u, t.socPct, t.usbOnline);
        }
        if (const uint32_t sec = __atomic_exchange_n(&chgSuspReqSec, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp) {
                Opd2515BatteryTelemetry t = {};
                getTelemetry(&t);
                uint32_t clamped = 0u;
                const int vrc = opd2515_power::chgSuspendValidate(t.valid, t.socPct, sec, &clamped);
                if (vrc != 0) {
                    sm8845_usbcon_printf("\r\n[bat] INPUT_SUSPEND REFUSED (rc=%d valid=%u soc=%u%% min=20%%)\r\n",
                                         vrc, t.valid, t.socPct);
                } else {
                    sendChgSuspendVal(0, "cmd-suspend");
                    if (suspTimer) suspTimer->setTimeoutMS(clamped * 1000u);
                    sm8845_usbcon_printf("[bat] INPUT_SUSPEND guard timer armed for %us (discard first 10s settle)\r\n", clamped);
                }
            }
        }
        for (;;) {
            uint32_t len = 0;
            IOSimpleLockLock(ringLock);
            if (ringCount > 0) {
                auto &s = ring[ringHead];
                len = s.len;
                memcpy(rxScratch, s.data, len);
                ringHead = (ringHead + 1u) % kRingSlots;
                ringCount--;
            }
            IOSimpleLockUnlock(ringLock);
            if (!len) break;
            handleMessage(rxScratch, len);
        }
    }

    void handleMessage(const uint8_t *msg, uint32_t len) {
        rxTotal++;
        if (len < 12) return;
        const uint32_t owner = le32(msg + 0);
        const uint32_t type  = le32(msg + 4);
        const uint32_t op    = le32(msg + 8);
        if (owner != kBattmgrOwner) {
            rxOthers++;
            PmicGlinkOwnerSlot match = {};
            glinkOwnerLock();
            for (uint32_t i = 0; i < kMaxGlinkOwners; ++i) {
                if (gGlinkOwners[i].owner == owner && gGlinkOwners[i].onRx) {
                    match = gGlinkOwners[i];
                    break;
                }
            }
            glinkOwnerUnlock();
            if (match.onRx) match.onRx(match.ctx, msg, len);
            return;
        }
        if (op == kOpNotification) {
            if (len >= 16u) lastNotif = le32(msg + 12);
            __atomic_add_fetch(&rxNotif, 1u, __ATOMIC_RELEASE);
            if (len >= 16u) opd2515_usb_on_battmgr_notif(le32(msg + 12));
            beginCycle();
            return;
        }
        rxAnswers++;
        if (op == kOpNotifyOff) {
            __atomic_add_fetch(&reportsOffAcks, 1u, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("[bat] reports off: reply type=%u len=%u word3=0x%x\r\n", type, len, len >= 16u ? le32(msg + 12) : 0u);
            return;
        }
        if (op == kOpNotifyReq) {
            __atomic_add_fetch(&reportsOnAcks, 1u, __ATOMIC_RELEASE);
            return;
        }
        if (type != kTypeRequest) return;
        if (op == opd2515_fastchg::kOpPpsReadBuf) {
            if (opd2515_fastchg::parsePpsReadBufResp(msg, len, pdoCache, &pdoCount, &pdoVmax, &pdoImax)) {
                __atomic_store_n(&pdoValid, 1u, __ATOMIC_RELEASE);
                __atomic_add_fetch(&pdoSeq, 1u, __ATOMIC_ACQ_REL);
                sm8845_usbcon_printf("[bat] PDO reply op=0x10004 len=%u cnt=%u vmax=%u imax=%u\r\n",
                                     len, pdoCount, pdoVmax, pdoImax);
            }
            return;
        }
        if (op == kOpSoccpGet && len >= 24) {
            const uint32_t prop = le32(msg + 12);
            const int32_t val   = static_cast<int32_t>(le32(msg + 16));
            const int32_t res   = static_cast<int32_t>(le32(msg + 20));
            if (prop == kPropOemTemp && res == 0) {
                // The watch sees every reading, so that a sensor that comes loose is noticed; the others only plausible ones.
                __atomic_store_n(&oemTempCentiC, val, __ATOMIC_RELEASE);
                __atomic_store_n(&oemTempValid, val > -2000 && val < 8000 ? 1u : 0u, __ATOMIC_RELEASE);
                seenMs[kPollCount] = nowMs();
                readAt[kPollCount] = sleepClockMs();
                watchTemp();
            }
            opd2515_usb_on_battmgr_soccp(op, prop, val, res);
            const uint32_t wantProp = __atomic_load_n(&oemGetPendingProp, __ATOMIC_ACQUIRE);
            const bool switchRead = prop == opd2515_aux::kSoccpPropOutputSuspend && chgSw.reading;
            const bool limitRead = prop == opd2515_power::kSoccpPropInputSuspend && inputLimitAsked && prop != wantProp;
            const bool ownRead = switchRead || limitRead;
            if (switchRead) onChargeSwitchRead(val, res);
            if (prop == opd2515_power::kSoccpPropInputSuspend) {
                inputLimitUa = val;
                inputLimitMs = res == 0 ? sleepClockMs() : 0;
                inputLimitAsked = false;
            }
            if (prop == wantProp || (wantProp == 0xffffffffu && !ownRead)) {
                __atomic_store_n(&lastSoccpProp, prop, __ATOMIC_RELEASE);
                __atomic_store_n(&lastSoccpVal, val, __ATOMIC_RELEASE);
                __atomic_store_n(&lastSoccpRes, res, __ATOMIC_RELEASE);
                if (prop == wantProp) {
                    __atomic_store_n(&oemGetPendingProp, 0xffffffffu, __ATOMIC_RELEASE);
                }
                __atomic_add_fetch(&oemGetSeq, 1u, __ATOMIC_ACQ_REL);
            }
            if (res != 0 || (!limitRead && prop != 7u && prop != 8u && prop != 16u && prop != 67u)) {
                sm8845_usbcon_printf("[bat] RO reply op=0x301 prop=%u res=%d val=%d (0x%x) len=%u\r\n",
                                     prop, res, val, static_cast<uint32_t>(val), len);
            }
            return;
        }
        if (op == kOpSoccpSet && len >= 16) {
            const uint32_t prop = (len >= 24) ? le32(msg + 12) : 0u;
            const int32_t  val  = (len >= 24) ? static_cast<int32_t>(le32(msg + 16)) : 0;
            const int32_t  res  = (len >= 24) ? static_cast<int32_t>(le32(msg + 20))
                                              : static_cast<int32_t>(le32(msg + 12));
            opd2515_usb_on_battmgr_soccp(op, prop, val, res);
            onInputAnswer(prop, res, len);
            if (prop == opd2515_aux::kSoccpPropFvMv && res != 0) opd2515_aux::chargeSwitchFvRefused(chgSw, sleepClockMs());
            if (prop == opd2515_aux::kSoccpPropFvMv && fvAsked) {
                fvAsked = false; // nobody waits for it
            } else if (opd2515_fastchg::setAnswerFor(__atomic_load_n(&oemSetWant, __ATOMIC_ACQUIRE), prop, chgSw.writing || fvAsked)) {
                __atomic_store_n(&oemSetWant, opd2515_fastchg::kNoSetProp, __ATOMIC_RELEASE);
                __atomic_store_n(&lastSoccpSetRes, res, __ATOMIC_RELEASE);
                __atomic_store_n(&lastSoccpSetLen, len, __ATOMIC_RELEASE);
                __atomic_add_fetch(&oemSetSeq, 1u, __ATOMIC_ACQ_REL);
            }
            sm8845_usbcon_printf("[bat] SET reply op=0x300 prop=%u res=%d len=%u active=%u\r\n",
                                 prop, res, len, __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE));
            // A short reply does not name the property.
            if (chgSw.writing && (prop == opd2515_aux::kSoccpPropOutputSuspend || len < 24)) {
                runChargeSwitch(opd2515_aux::chargeSwitchOnWriteReply(chgSw, res, sleepClockMs()));
            }
            return;
        }
        if (len < 24) {
            if (op == kOpBattGet || op == kOpUsbGet) rxMismatch++;
            return;
        }
        const uint32_t prop = le32(msg + 12);
        const int32_t val   = static_cast<int32_t>(le32(msg + 16));
        const int32_t res   = static_cast<int32_t>(le32(msg + 20));

        if (scanning && inFlight && op == scanOp && prop == scanProp) {
            reqTimer->cancelTimeout();
            inFlight = false;
            lastProgressMs = nowMs();
            sm8845_usbcon_printf("[bat]   scan op=0x%02x prop=%2u -> res=%d val=%d (0x%x)\r\n",
                                 op, prop, res, val, static_cast<uint32_t>(val));
            scanProp++;
            pumpNext();
            return;
        }
        if (!inFlight || cursor >= kPollCount ||
            op != kPollList[cursor].op || prop != kPollList[cursor].prop) {
            if (op == kOpBattGet || op == kOpUsbGet) rxMismatch++;
            return;
        }

        reqTimer->cancelTimeout();
        inFlight = false;
        lastProgressMs = nowMs();
        if (res == 0) {
            rxOk++;
            vals[cursor] = val;
            validMask |= (1u << cursor);
            seenMs[cursor] = nowMs();
            readAt[cursor] = sleepClockMs();
            if (cursor == 5u) watchTemp();
        } else {
            rxErr++;
            validMask &= ~(1u << cursor);
        }
        if (cursor == kPollOnline) {
            __atomic_add_fetch(&onlineSeq, 1u, __ATOMIC_RELEASE);
        }
        if (advanceAsleep()) return;
        if (stepCursor() >= kPollCount) finishCycle();
        else pumpNext();
    }

    void setNum(const char *key, int64_t val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 32);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }

    void setFlag(const char *key, bool val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }

    void setStr(const char *key, const char *val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *s = OSString::withCString(val);
        if (sym && s) setPSProperty(sym, s);
        OSSafeReleaseNULL(s);
        OSSafeReleaseNULL(sym);
    }

    AppleSmartBatteryPack *pack = nullptr;
    AppleSmartBatteryBank *bank = nullptr;

    struct IntoDictionary {
        OSDictionary *d;
        void operator()(const char *key, int64_t val) const {
            // 64 bits, or a current drawn from the battery reads as four billion mA.
            if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 64)) {
                d->setObject(key, n);
                n->release();
            }
        }
        void operator()(const char *key, const char *val) const {
            if (OSString *s = OSString::withCString(val)) {
                d->setObject(key, s);
                s->release();
            }
        }
    };

    void publishPack(const opd2515_battery::PackReading &r) {
        OSDictionary *d = OSDictionary::withCapacity(20);
        if (!d) return;
        opd2515_battery::describePack(r, IntoDictionary{d});
        if (const OSSymbol *k = OSSymbol::withCString("BatteryData")) {
            setPSProperty(k, d);
            k->release();
        }
        const bool fresh = !pack;
        if (fresh) {
            AppleSmartBatteryPack *p = new AppleSmartBatteryPack;
            AppleSmartBatteryBank *b = new AppleSmartBatteryBank;
            const bool attached = p && b && p->init() && b->init() &&
                p->setProperty("ID", 0ULL, 32) && p->setProperty("BankCount", 1ULL, 32) &&
                b->setProperty("ID", 0ULL, 32) && p->attach(this);
            if (attached && b->attach(p)) {
                pack = p;
                bank = b;
            } else {
                if (attached) p->detach(this); // the registry holds a reference while it is attached
                OSSafeReleaseNULL(b);
                OSSafeReleaseNULL(p);
            }
        }
        if (pack) {
            pack->setProperty("BatteryData", d);
            bank->setProperty("BatteryData", d);
            if (fresh) { // only now: powerd reads BatteryData as soon as it sees them
                pack->registerService();
                bank->registerService();
            }
        }
        d->release();
    }

    void finishCycle() {
        cycles++;
        lastFinishMs = nowMs();
        if (cycleMask != kPollAll) { // the values for the charging thread only; macOS and the charge switch look every 5 s
            askOemTemp();
            return;
        }
        const auto has = [&](unsigned idx) -> bool { return ((validMask >> idx) & 1u) != 0; };
        int pct = 50;
        if (has(2)) {
            int raw = vals[2];
            pct = (raw > 100) ? ((raw + 50) / 100) : raw;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
        }
        const bool present  = !has(1) || vals[1] != 0;
        const bool ownBus   = opd2515_usb_is_own_bus() != 0;
        const bool ext      = !ownBus && has(10) && vals[10] != 0;
        // One unanswered charger question is not an unplug.
        const bool powered  = !ownBus && (ext || !has(10)) && __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) == 0u;
        const uint32_t shown = has(2) ? opd2515_aux::shownSocEval(shownSoc, powered, chgSw.stop != opd2515_aux::kStopNone,
                                                                 static_cast<uint32_t>(pct), sleepClockMs())
                                      : shownSoc.pct != 0u ? shownSoc.pct : static_cast<uint32_t>(pct);
        const bool full     = shownSoc.full || (has(0) && vals[0] == 4);
        const int mv        = has(3) ? (vals[3] / 1000) : 0;
        const int ma        = has(4) ? opd2515_power::batteryRawUaToSignedMa(vals[4]) : 0; // macOS: positive = charging
        const int temp      = has(5) ? vals[5] : 0;           // 0.01 C (e.g. 3300 = 33.00 C)
        const bool fc       = (__atomic_load_n(&fcActive, __ATOMIC_ACQUIRE) != 0u);
        const bool charging = !ownBus && !shownSoc.full && ((has(0) && vals[0] == 1) || (ext && !full && fc && ma > 50));

        setBatteryInstalled(present);
        setExternalConnected(ext);
        setExternalChargeCapable(ext);
        setFlag("AppleRawExternalConnected", ext);
        setIsCharging(charging);
        setFlag("FullyCharged", full);
        setAtCriticalLevel(!ext && pct <= 5);
        (void)updateAndPublishTimeTelemetry(present, ext, charging, full, ma);
        setCurrentCapacity(shown);
        setMaxCapacity(100u);
        if (mv > 0) setVoltage(static_cast<unsigned>(mv));
        setAmperage(ma);
        setNum("InstantAmperage", ma);
        if (has(5) && temp > -2000 && temp < 8000) setNum("Temperature", temp);
        if (has(6) && vals[6] > 0) setNum("AppleRawCurrentCapacity", vals[6] / 1000);
        if (has(7) && vals[7] >= 0) setCycleCount(static_cast<unsigned>(vals[7]));
        if (has(9) && vals[9] > 0) {
            setNum("AppleRawMaxCapacity", vals[9] / 1000);
            setNum("NominalChargeCapacity", vals[9] / 1000);
        }
        if (has(8) && vals[8] > 0) setNum("DesignCapacity", vals[8] / 1000);

        if (OSDictionary *adapter = OSDictionary::withCapacity(5)) {
            uint32_t fam = 0xe0004007u;
            if (has(13)) {
                switch (vals[13]) {
                case 1: fam = 0xe0004000u; break; // USB host SDP
                case 2: fam = 0xe0004004u; break; // DCP
                case 3: fam = 0xe0004005u; break; // CDP
                case 5: fam = 0xe0004009u; break; // Type-C
                case 6: case 7: case 8: fam = 0xe000400au; break; // USB-PD
                default: break;
                }
            }
            if (OSNumber *fn = OSNumber::withNumber(fam, 32)) {
                adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fn);
                fn->release();
            }
            if (ext) {
                const bool adapterFc = (__atomic_load_n(&fcActive, __ATOMIC_ACQUIRE) != 0u);
                const uint32_t fcV = __atomic_load_n(&fcVbusMv, __ATOMIC_ACQUIRE);
                const uint32_t fcI = __atomic_load_n(&fcIbusMa, __ATOMIC_ACQUIRE);
                const int umv = (adapterFc && fcV > 0u) ? static_cast<int>(fcV)
                                                 : (has(11) ? (vals[11] / 1000) : 5000);
                const int uma = (adapterFc && fcI > 0u) ? static_cast<int>(fcI)
                                                 : (has(12) ? (vals[12] / 1000) : 500);
                if (adapterFc) {
                    if (OSNumber *fn = OSNumber::withNumber(0xe000400au, 32)) {
                        adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fn);
                        fn->release();
                    }
                }
                const int watts = (umv > 0 && uma > 0) ? ((umv * uma + 500000) / 1000000) : 0;
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(watts), 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n); n->release();
                }
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(umv), 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsVoltage, n); n->release();
                }
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(uma), 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n); n->release();
                }
            }
            if (const OSSymbol *ak = OSSymbol::withCString(kIOPMPSAdapterDetailsKey)) {
                setPSProperty(ak, adapter);
                ak->release();
            }
            adapter->release();
        }

        constexpr uint32_t kPackProps = 0x3fcu; // kPollList[2]..[9]: a value not read yet must not count as 0 mAh
        if ((validMask & kPackProps) == kPackProps && vals[6] > 0 && vals[7] >= 0 && vals[8] > 0 && vals[9] > 0 &&
            opd2515_battery::packTemperatureValid(temp)) {
            publishPack({pct, mv, ma, temp, vals[6] / 1000, vals[9] / 1000, vals[8] / 1000, vals[7],
                         opd2515_battery::packFull(has(0) && vals[0] == 4, pct)});
        }

        if (!published && validMask != 0) {
            published = true;
            registerService();
            sm8845_usbcon_printf("[bat] IOPMPowerSource published! pct=%d%% ext=%u chg=%u %dmV %dmA temp=%d.%02dC\r\n",
                                 pct, ext ? 1u : 0u, charging ? 1u : 0u, mv, ma, temp / 100, (temp < 0 ? -temp : temp) % 100);
        }
        updateStatus();
        evalChargeLimitLocked(has(2), ext, static_cast<uint32_t>(pct));
        if (!ext) {
            __atomic_store_n(&pdoValid, 0u, __ATOMIC_RELEASE);
        }
        askOemTemp();
    }

public:
    bool isChannelUp() const {
        return __atomic_load_n(&chanUp, __ATOMIC_ACQUIRE) != 0u;
    }

    int sendRaw(const void *data, uint32_t len) {
        if (!chan || !isChannelUp() || !data || len < 12u || len > kMaxMsg) return -19;
        return opd2515_glink_send(chan, data, len);
    }

    bool startBattery() {
        bzero(vals, sizeof(vals));
        uint32_t bootLim = 0u;
        (void)PE_parse_boot_argn("opd-chglimit", &bootLim, sizeof(bootLim));
        if (bootLim >= opd2515_aux::kChgLimitMinPct && bootLim < 100u) {
            opd2515_aux::chargeLimitInit(chgLimit, true, static_cast<uint8_t>(bootLim));
        } else {
            opd2515_aux::chargeLimitInit(chgLimit, false, 80u);
        }
        ringLock = IOSimpleLockAlloc();
        wl = IOWorkLoop::workLoop();
        if (!ringLock || !wl) return false;
        inbox = IOInterruptEventSource::interruptEventSource(this, onInbox);
        reqTimer = IOTimerEventSource::timerEventSource(this, onReqTimeout);
        refreshTimer = IOTimerEventSource::timerEventSource(this, onRefresh);
        suspTimer = IOTimerEventSource::timerEventSource(this, onSuspTimeout);
        if (!inbox || !reqTimer || !refreshTimer || !suspTimer) return false;
        IOEventSource *sources[] = {inbox, reqTimer, refreshTimer, suspTimer};
        for (unsigned i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
            const IOReturn rc = wl->addEventSource(sources[i]);
            if (rc != kIOReturnSuccess) {
                __atomic_fetch_add(&timerAddErr, 1u, __ATOMIC_RELAXED);
                sm8845_usbcon_printf("[bat] addEventSource[%u] failed rc=0x%x\r\n", i, static_cast<unsigned>(rc));
                while (i) wl->removeEventSource(sources[--i]);
                OSSafeReleaseNULL(inbox);
                OSSafeReleaseNULL(reqTimer);
                OSSafeReleaseNULL(refreshTimer);
                OSSafeReleaseNULL(suspTimer);
                OSSafeReleaseNULL(wl);
                IOSimpleLockFree(ringLock);
                ringLock = nullptr;
                return false;
            }
        }

        if (!IOPMPowerSource::init() || !attach(getPlatform()) || !start(getPlatform())) return false;
        // Stock sysfs only reports the generic "oplus battery" model and no vendor.
        setStr("DeviceName", "OPD2515");
        setStr(kIOPMPSManufacturerKey, "OPPO");

        const OpdGlinkClient cb = { onState, onReceive };
        chan = opd2515_glink_register(OPD_EDGE_SOCCP, "PMIC_RTR_SOCCP_APPS", 560u, 8u, 1, &cb, this);
        return chan != nullptr;
    }

    void triggerScan() {
        __atomic_store_n(&scanReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void getTelemetry(Opd2515BatteryTelemetry *out) {
        if (!out) return;
        memset(out, 0, sizeof(*out));
        out->up = wasUp ? 1u : 0u;
        const uint32_t vm = validMask;
        const auto has = [&](unsigned idx) -> bool { return ((vm >> idx) & 1u) != 0; };
        if (has(2)) {
            int raw = vals[2];
            int pct = (raw > 100) ? ((raw + 50) / 100) : raw;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            out->socPct = static_cast<uint8_t>(pct);
        }
        if (has(3) && has(4)) {
            out->valid = 1u;
            opd2515_power::computeBatteryPower(vals[3], vals[4], out);
        } else if (has(3)) {
            out->vbatMv = vals[3] / 1000;
        }
        if (has(5)) {
            out->tempValid = 1u;
            out->batCentiC = vals[5];
        }
        if (has(10)) {
            out->onlineValid = 1u;
            out->usbOnline = (vals[10] != 0) ? 1u : 0u;
        }
        if (has(11)) out->vbusMv    = vals[11] / 1000;
        if (has(12)) out->ibusMa    = vals[12] / 1000;
        if (has(6))  out->chargeUah = vals[6];
        if (has(13)) out->usbType   = static_cast<uint8_t>(vals[13] & 0xff);
        out->chgSusp = __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) ? 1u : 0u;
    }

    // For the charging thread: how old each value is, and the temperature with the pumps' step added back.
    void getSample(opd2515_watch::BatterySample *out) const {
        using namespace opd2515_watch;
        const bool real = guards();   // a value read before a sleep is as old as the sleep was long
        const uint64_t now = real ? sleepClockMs() : nowMs();
        const auto age = [&](unsigned i) { return sampleAge(real ? readAt[i] : seenMs[i], now); };
        *out = {};
        out->up = wasUp;
        out->tempOk = watchTempOk;
        out->ageMs[kSoc] = age(2u);
        out->ageMs[kVolt] = age(3u);
        out->ageMs[kCurr] = age(4u);
        out->ageMs[kTemp] = age(5u);
        out->ageMs[kOemTemp] = age(kPollCount);
        out->socPct = static_cast<uint32_t>(vals[2] > 100 ? (vals[2] + 50) / 100 : vals[2]);
        out->vbatMv = vals[3] / 1000;
        out->ibatMa = -vals[4] / 1000;
        out->centiC = watchCentiC;
        out->oemCentiC = oemTempCentiC;
        out->hidden = tempWatch.hidden;
        out->vbusMv = vals[11] / 1000;
        out->vbusAgeMs = age(11u);
    }

    void setFastPoll(uint32_t on) {
        if (__atomic_exchange_n(&fastPoll, on, __ATOMIC_ACQ_REL) != on && on != 0u) requestRefresh();
    }
    uint32_t inputIsOff() const { return __atomic_load_n(&inputOff, __ATOMIC_ACQUIRE); }
    void setPumps(uint32_t on) { __atomic_store_n(&pumpsOn, on, __ATOMIC_RELEASE); }

    // A question of a poll cycle or about the charge switch is still open, or its answer leads to another one.
    bool asking() const {
        return __atomic_load_n(&inFlight, __ATOMIC_ACQUIRE) || __atomic_load_n(&retryPending, __ATOMIC_ACQUIRE) ||
               __atomic_load_n(&sleepCheck, __ATOMIC_ACQUIRE) || __atomic_load_n(&chgSw.reading, __ATOMIC_ACQUIRE) ||
               __atomic_load_n(&chgSw.writing, __ATOMIC_ACQUIRE);
    }
    opd2515_wake::BatteryMsgs msgs() const { return { notifs(), rxAnswers, rxOthers, lastNotif }; }
    uint32_t notifs() const { return __atomic_load_n(&rxNotif, __ATOMIC_ACQUIRE); }
    uint32_t onlineQuestions() const { return __atomic_load_n(&onlineAsks, __ATOMIC_ACQUIRE); }
    uint32_t onlineAnswers(uint32_t *online) const {
        const uint32_t seq = __atomic_load_n(&onlineSeq, __ATOMIC_ACQUIRE);
        *online = ((validMask >> kPollOnline) & 1u) != 0u && vals[kPollOnline] != 0 ? 1u : 0u;
        return seq;
    }
    void systemSleep(bool on) {
        __atomic_store_n(&asleep, on ? 1u : 0u, __ATOMIC_RELEASE);
        if (!on) requestRefresh();
    }
    void setReportsOff(bool off) {
        __atomic_store_n(&reportsOffWant, off ? 1u : 0u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }
    uint32_t reportsOffReplies() const { return __atomic_load_n(&reportsOffAcks, __ATOMIC_ACQUIRE); }
    uint32_t reportsOnReplies() const { return __atomic_load_n(&reportsOnAcks, __ATOMIC_ACQUIRE); }
    void requestRefresh() {
        __atomic_store_n(&refreshReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void requestProbeSuspRo() {
        __atomic_store_n(&probeSuspReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    int requestChgSuspend(uint32_t sec) {
        if (!wasUp) return -19;
        Opd2515BatteryTelemetry t = {};
        getTelemetry(&t);
        uint32_t clamped = 0u;
        const int vrc = opd2515_power::chgSuspendValidate(t.valid, t.socPct, sec, &clamped);
        if (vrc != 0) {
            sm8845_usbcon_printf("\r\n[bat] INPUT_SUSPEND REFUSED (rc=%d valid=%u soc=%u%% min=20%%)\r\n",
                                 vrc, t.valid, t.socPct);
            return vrc;
        }
        __atomic_store_n(&chgSuspReqSec, clamped, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    void requestProbeOutSuspRo() {
        __atomic_store_n(&probeOutSuspReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void requestChgResume() {
        __atomic_store_n(&chgResumeReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void requestChargeLimit(bool enable, uint32_t limitPct) {
        __atomic_store_n(&chgLimitReqEn, enable ? 1u : 0u, __ATOMIC_RELEASE);
        if (limitPct > 0u) __atomic_store_n(&chgLimitReqPct, limitPct, __ATOMIC_RELEASE);
        __atomic_store_n(&chgLimitSetReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    // The battery thread reads the byte at its next evaluation.
    void requestChargeGap(uint32_t pct) {
        __atomic_store_n(&chgLimit.gapPct, static_cast<uint8_t>(pct), __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }
    uint32_t chargeGap() const {
        const uint8_t g = __atomic_load_n(&chgLimit.gapPct, __ATOMIC_ACQUIRE);
        return g != 0u ? g : opd2515_aux::kChgLimitHystPct;
    }

    void getChargeLimitState(uint8_t *outOn, uint8_t *outPct, uint8_t *outPaused) const {
        const uint32_t pending = __atomic_load_n(&chgLimitSetReq, __ATOMIC_ACQUIRE);
        if (pending) {
            if (outOn) *outOn = __atomic_load_n(&chgLimitReqEn, __ATOMIC_ACQUIRE) ? 1u : 0u;
            uint32_t rp = __atomic_load_n(&chgLimitReqPct, __ATOMIC_ACQUIRE);
            if (outPct) *outPct = static_cast<uint8_t>(rp ? rp : chgLimit.limitPct);
        } else {
            if (outOn) *outOn = chgLimit.enabled ? 1u : 0u;
            if (outPct) *outPct = chgLimit.limitPct;
        }
        if (outPaused) *outPaused = __atomic_load_n(&chgLimitPaused, __ATOMIC_ACQUIRE) ? 1u : 0u;
    }

    void dumpChargeLimit() {
        Opd2515BatteryTelemetry t = {};
        getTelemetry(&t);
        sm8845_usbcon_printf(
            "\r\n[bat] limit: en=%u cap=%u%% hyst=%u%% paused=%u pauses=%u resumes=%u | soc=%u%% usb=%u bat_ma=%d\r\n",
            chgLimit.enabled ? 1u : 0u, chgLimit.limitPct, chargeGap(),
            __atomic_load_n(&chgLimitPaused, __ATOMIC_ACQUIRE),
            chgLimit.pauseCount, chgLimit.resumeCount,
            t.socPct, t.usbOnline, t.ibatMa);
        sm8845_usbcon_printf(
            "[bat] charge switch: last=%u confirmed=%u hold=%u temp=%u pending=%u resumes=%u low=%u checked=%u\r\n",
            chgSw.target ? 1u : 0u, chgSw.confirmed ? 1u : 0u, chgSw.hold ? 1u : 0u,
            chgSw.tempStop ? 1u : 0u,
            opd2515_aux::chargeSwitchWritePending(chgSw) ? 1u : 0u, chgSw.resumes, chgSw.low ? 1u : 0u,
            chgSw.plugChecked ? 1u : 0u);
        sm8845_usbcon_printf(
            "[bat] end of charge: full=%u over=%u shown=%u%% fv=%dmV (lowered %d, sent %d) counts over=%u hard=%u full=%u | input %dmA of %dmA\r\n",
            chgSw.stop == opd2515_aux::kStopFull ? 1u : 0u, chgSw.stop == opd2515_aux::kStopOver ? 1u : 0u, shownSoc.pct,
            opd2515_aux::chargeSwitchFvMv(chgSw), chgSw.fvTrimMv, chgSw.fvSentMv, chgSw.overCount, chgSw.hardCount, chgSw.fullCount,
            t.ibusMa, inputLimitMs != 0 ? inputLimitUa / 1000 : 0);
    }

    void emergencyRestoreSync() {
        if (!wasUp || !chan) return;
        if (__atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE)) {
            uint8_t pkt[24] = {};
            opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_power::kSoccpPropInputSuspend, -1);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
            opd2515_charge::inputRelease(input, false);
            __atomic_store_n(&chgSuspActive, 0u, __ATOMIC_RELEASE);
        }
        // The firmware keeps a 0 across the restart. After the end of charge or a temperature stop 1 is written too: the
        // firmware has its own limits, and this driver looks again once it runs.
        if (chgSw.wroteOff) (void)sendChargeSwitch(true);
    }

    // Charging is to stay off, for the charge limit, after the end of charge or because of the temperature.
    uint32_t getChgHeld() const {
        return __atomic_load_n(&chgHeld, __ATOMIC_ACQUIRE);
    }

    int getSoccpTemp(int32_t *outCentiC) const {
        if (!__atomic_load_n(&oemTempValid, __ATOMIC_ACQUIRE)) return -1;
        if (outCentiC) *outCentiC = __atomic_load_n(&oemTempCentiC, __ATOMIC_ACQUIRE);
        return 0;
    }

    int requestSoccpGetRo(uint32_t prop) {
        if (!wasUp) return -19;
        __atomic_store_n(&oemGetPendingProp, prop, __ATOMIC_RELEASE);
        __atomic_store_n(&oemGetProp, prop, __ATOMIC_RELEASE);
        __atomic_store_n(&oemGetReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    int requestSoccpSet(uint32_t prop, int32_t val) {
        if (!wasUp || !ringLock) return -19;
        bool queued = false;
        IOSimpleLockLock(ringLock);
        for (uint32_t i = 0u; i < oemSetCount; ++i) {
            uint32_t slot = (oemSetHead + i) % kOemSetQCap;
            if (oemSetQ[slot].prop == prop) {
                oemSetQ[slot].val = val;
                queued = true;
                break;
            }
        }
        if (!queued && oemSetCount < kOemSetQCap) {
            uint32_t slot = (oemSetHead + oemSetCount) % kOemSetQCap;
            oemSetQ[slot].prop = prop;
            oemSetQ[slot].val  = val;
            oemSetCount++;
            queued = true;
        }
        IOSimpleLockUnlock(ringLock);
        if (!queued) return -16; // EBUSY
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    // Returns the count of answers so far. Later ones to other settings, and late ones after kNoSetProp, do not reach the thread.
    uint32_t expectSet(uint32_t prop) {
        const uint32_t seq = __atomic_load_n(&oemSetSeq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&oemSetWant, prop, __ATOMIC_RELEASE);
        return seq;
    }

    int requestPdoRo() {
        if (!wasUp) return -19;
        __atomic_store_n(&pdoValid, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&pdoReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    int getSoccpLast(uint32_t prop, int32_t *outVal, int32_t *outRes) const {
        if (__atomic_load_n(&lastSoccpProp, __ATOMIC_ACQUIRE) != prop) return -1;
        if (outVal) *outVal = __atomic_load_n(&lastSoccpVal, __ATOMIC_ACQUIRE);
        if (outRes) *outRes = __atomic_load_n(&lastSoccpRes, __ATOMIC_ACQUIRE);
        return 0;
    }

    void getSoccpSeqs(uint32_t *outGetSeq, uint32_t *outSetSeq,
                      int32_t *outSetRes, uint32_t *outSetLen,
                      uint32_t *outPdoSeq) const {
        if (outGetSeq) *outGetSeq = __atomic_load_n(&oemGetSeq, __ATOMIC_ACQUIRE);
        if (outSetSeq) *outSetSeq = __atomic_load_n(&oemSetSeq, __ATOMIC_ACQUIRE);
        if (outSetRes) *outSetRes = __atomic_load_n(&lastSoccpSetRes, __ATOMIC_ACQUIRE);
        if (outSetLen) *outSetLen = __atomic_load_n(&lastSoccpSetLen, __ATOMIC_ACQUIRE);
        if (outPdoSeq) *outPdoSeq = __atomic_load_n(&pdoSeq, __ATOMIC_ACQUIRE);
    }

    void getRawStatus(int32_t *outBatStatus, int32_t *outRawUsbType,
                      uint32_t *outValidMask) const {
        if (outBatStatus) *outBatStatus = vals[0];
        if (outRawUsbType) *outRawUsbType = vals[13];
        if (outValidMask) *outValidMask = validMask;
    }

    int getPdoCache(uint32_t outPdos[7], uint32_t *outCount, uint32_t *outVmax, uint32_t *outImax) const {
        if (!__atomic_load_n(&pdoValid, __ATOMIC_ACQUIRE)) return -1;
        if (outPdos) memcpy(outPdos, pdoCache, sizeof(pdoCache));
        if (outCount) *outCount = pdoCount;
        if (outVmax) *outVmax = pdoVmax;
        if (outImax) *outImax = pdoImax;
        return 0;
    }

    void setFastChgInfo(uint32_t active, uint32_t vbusMv, uint32_t ibusMa) {
        __atomic_store_n(&fcVbusMv, vbusMv, __ATOMIC_RELEASE);
        __atomic_store_n(&fcIbusMa, ibusMa, __ATOMIC_RELEASE);
        __atomic_store_n(&fcActive, active, __ATOMIC_RELEASE);
    }

    void dump() {
        Opd2515BatteryTelemetry t = {};
        getTelemetry(&t);
        int bcAbs = (t.batCentiC < 0) ? -t.batCentiC : t.batCentiC;
        sm8845_usbcon_printf("\r\n[bat] up=%u pub=%u cyc=%u rx(tot=%u ok=%u err=%u notif=%u to=%u) valid=0x%x\r\n",
                             wasUp ? 1u : 0u, published ? 1u : 0u, cycles, rxTotal, rxOk, rxErr, rxNotif, timeouts, validMask);
        sm8845_usbcon_printf("[bat] power: battery_mv=%d battery_ma=%d dischg=%u power_mw=%d soc=%u%% bat_c=%d.%02d usb=%u(%dmV/%dmA)\r\n",
                             t.vbatMv, t.ibatMa, t.dischg, t.powerMw, t.socPct,
                             t.batCentiC / 100, bcAbs % 100, t.usbOnline, t.vbusMv, t.ibusMa);
        for (unsigned i = 0; i < kPollCount; ++i) {
            if ((validMask >> i) & 1u) {
                sm8845_usbcon_printf("[bat]   [%2u] op=0x%02x prop=%2u val=%d\r\n",
                                     i, kPollList[i].op, kPollList[i].prop, vals[i]);
            }
        }
    }
};

OSDefineMetaClassAndStructors(Opd2515Battery, IOPMPowerSource)

namespace {
bool gClassRegistered = false;
Opd2515Battery *gBattery = nullptr;
bool gResetHookRegistered = false;

void batteryResetHook(void) {
    if (gBattery) gBattery->emergencyRestoreSync();
}
}

extern "C" void opd2515_battery_init(void) {
    // Wait until explicitly started (`opd2515_battery_start_live`), keeping boot strictly zero-risk
}

extern "C" void opd2515_battery_start_live(void) {
    if (gBattery) return;
    if (!gClassRegistered) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            sm8845_usbcon_printf("[bat] preModLoad failed\r\n");
            return;
        }
        opd2515_battery_static_init();
        if (OSMetaClass::postModLoad(handle)) {
            sm8845_usbcon_printf("[bat] postModLoad failed\r\n");
            return;
        }
        gClassRegistered = true;
    }
    gBattery = new Opd2515Battery;
    if (!gBattery || !gBattery->startBattery()) {
        sm8845_usbcon_printf("[bat] Opd2515Battery start failed\r\n");
        OSSafeReleaseNULL(gBattery);
        return;
    }
    if (!gResetHookRegistered) {
        sm8845_usbcon_register_reset_hook(batteryResetHook);
        gResetHookRegistered = true;
    }
    sm8845_usbcon_printf("[bat] Opd2515Battery registered on PMIC_RTR_SOCCP_APPS\r\n");
}

extern "C" void opd2515_battery_dump(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started; run `rproc soccp` first\r\n");
        return;
    }
    gBattery->dump();
}

extern "C" void opd2515_battery_scan(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started; run `rproc soccp` first\r\n");
        return;
    }
    gBattery->triggerScan();
}

extern "C" void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out) {
    if (!out) return;
    if (!gBattery) {
        memset(out, 0, sizeof(*out));
        return;
    }
    gBattery->getTelemetry(out);
}

// Notifications from the charging firmware since boot: a charger came or went, among others.
extern "C" uint32_t opd2515_battery_notifs(void) {
    return gBattery ? gBattery->notifs() : 0u;
}

// Counts the firmware's answers to "is a charger connected" and gives the last one.
extern "C" uint32_t opd2515_battery_online_answers(uint32_t *online) {
    *online = 0u;
    return gBattery ? gBattery->onlineAnswers(online) : 0u;
}

// Counts the questions "is a charger connected" that went out to the firmware. A refresh that finds another question still open
// sends none.
extern "C" uint32_t opd2515_battery_online_asks(void) {
    return gBattery ? gBattery->onlineQuestions() : 0u;
}

extern "C" bool opd2515_battery_asking(void) { return gBattery && gBattery->asking(); }

extern "C" void opd2515_battery_msgs(opd2515_wake::BatteryMsgs *out) {
    *out = gBattery ? gBattery->msgs() : opd2515_wake::BatteryMsgs{};
}

extern "C" void opd2515_battery_system_sleep(int on) {
    if (gBattery) gBattery->systemSleep(on != 0);
}

extern "C" void opd2515_battery_refresh_now(void) {
    if (gBattery) gBattery->requestRefresh();
}

// kern.opd2515.sleep_battery_mute: asks the battery service to stop (off) or resume its reports. Sent from the driver's work loop.
extern "C" void opd2515_battery_reports_off(int off) {
    if (gBattery) gBattery->setReportsOff(off != 0);
}

// Replies of the firmware to the request that stops the reports, since boot.
extern "C" uint32_t opd2515_battery_reports_off_replies(void) {
    return gBattery ? gBattery->reportsOffReplies() : 0u;
}

// Replies of the firmware to the request for the reports (op 0x04), since boot.
extern "C" uint32_t opd2515_battery_reports_on_replies(void) {
    return gBattery ? gBattery->reportsOnReplies() : 0u;
}

extern "C" void opd2515_battery_probe_susp_ro(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->requestProbeSuspRo();
}

extern "C" void opd2515_battery_probe_out_susp_ro(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->requestProbeOutSuspRo();
}

extern "C" int opd2515_battery_chg_suspend(uint32_t sec) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return -19;
    }
    return gBattery->requestChgSuspend(sec);
}

extern "C" void opd2515_battery_chg_resume(void) {
    if (gBattery) gBattery->requestChgResume();
}

extern "C" void opd2515_battery_set_charge_limit(int enable, uint32_t limitPct) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->requestChargeLimit(enable != 0, limitPct);
}

extern "C" void opd2515_battery_set_charge_gap(uint32_t pct) {
    if (gBattery) gBattery->requestChargeGap(pct);
}

extern "C" uint32_t opd2515_battery_get_charge_gap(void) {
    return gBattery ? gBattery->chargeGap() : opd2515_aux::kChgLimitHystPct;
}

extern "C" void opd2515_battery_dump_charge_limit(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->dumpChargeLimit();
}

extern "C" int opd2515_battery_soccp_get_ro(uint32_t prop) {
    return gBattery ? gBattery->requestSoccpGetRo(prop) : -19;
}

extern "C" int opd2515_battery_soccp_set(uint32_t prop, int32_t val) {
    return gBattery ? gBattery->requestSoccpSet(prop, val) : -19;
}

extern "C" uint32_t opd2515_battery_expect_set(uint32_t prop) {
    return gBattery ? gBattery->expectSet(prop) : 0u;
}

extern "C" uint32_t opd2515_battery_input_is_off(void) {
    return gBattery ? gBattery->inputIsOff() : 0u;
}

extern "C" void opd2515_battery_get_sample(opd2515_watch::BatterySample *out) {
    *out = {};
    if (gBattery) gBattery->getSample(out);
}

extern "C" void opd2515_battery_set_fast_poll(uint32_t on) {
    if (gBattery) gBattery->setFastPoll(on);
}

extern "C" void opd2515_battery_set_pumps(uint32_t on) {
    if (gBattery) gBattery->setPumps(on);
}

extern "C" int opd2515_battery_req_pdo_ro(void) {
    return gBattery ? gBattery->requestPdoRo() : -19;
}

extern "C" int opd2515_battery_get_soccp_last(uint32_t prop, int32_t *outVal, int32_t *outRes) {
    return gBattery ? gBattery->getSoccpLast(prop, outVal, outRes) : -19;
}

extern "C" void opd2515_battery_get_soccp_seqs(uint32_t *outGetSeq, uint32_t *outSetSeq,
                                               int32_t *outSetRes, uint32_t *outSetLen,
                                               uint32_t *outPdoSeq) {
    if (!gBattery) {
        if (outGetSeq) *outGetSeq = 0u;
        if (outSetSeq) *outSetSeq = 0u;
        if (outSetRes) *outSetRes = -19;
        if (outSetLen) *outSetLen = 0u;
        if (outPdoSeq) *outPdoSeq = 0u;
        return;
    }
    gBattery->getSoccpSeqs(outGetSeq, outSetSeq, outSetRes, outSetLen, outPdoSeq);
}

extern "C" void opd2515_battery_get_raw_status(int32_t *outBatStatus, int32_t *outRawUsbType,
                                               uint32_t *outValidMask) {
    if (!gBattery) {
        if (outBatStatus) *outBatStatus = -1;
        if (outRawUsbType) *outRawUsbType = -1;
        if (outValidMask) *outValidMask = 0u;
        return;
    }
    gBattery->getRawStatus(outBatStatus, outRawUsbType, outValidMask);
}

extern "C" int opd2515_battery_get_pdo_cache(uint32_t outPdos[7], uint32_t *outCount,
                                             uint32_t *outVmax, uint32_t *outImax) {
    return gBattery ? gBattery->getPdoCache(outPdos, outCount, outVmax, outImax) : -19;
}

extern "C" void opd2515_battery_set_fastchg_info(uint32_t active, uint32_t vbusMv, uint32_t ibusMa) {
    if (gBattery) gBattery->setFastChgInfo(active, vbusMv, ibusMa);
}

extern "C" uint32_t opd2515_battery_get_chg_limit_paused(void) {
    return gBattery ? gBattery->getChgHeld() : 0u;
}

extern "C" int opd2515_battery_get_soccp_temp(int32_t *outCentiC) {
    return gBattery ? gBattery->getSoccpTemp(outCentiC) : -1;
}

extern "C" void opd2515_battery_get_charge_limit(uint8_t *outOn, uint8_t *outPct, uint8_t *outPaused) {
    if (!gBattery) {
        if (outOn) *outOn = 0u;
        if (outPct) *outPct = 80u;
        if (outPaused) *outPaused = 0u;
        return;
    }
    gBattery->getChargeLimitState(outOn, outPct, outPaused);
}

extern "C" int opd2515_pmic_glink_register_owner(uint32_t owner, OpdPmicGlinkStateCb onState,
                                                 OpdPmicGlinkRxCb onRx, void *ctx) {
    if (owner == 0u || owner == kBattmgrOwner) return -22;
    int slot = -1;
    glinkOwnerLock();
    for (uint32_t i = 0; i < kMaxGlinkOwners; ++i) {
        if (gGlinkOwners[i].owner == owner) { slot = static_cast<int>(i); break; }
        if (slot < 0 && gGlinkOwners[i].owner == 0u) slot = static_cast<int>(i);
    }
    if (slot >= 0) {
        gGlinkOwners[slot].owner   = owner;
        gGlinkOwners[slot].onState = onState;
        gGlinkOwners[slot].onRx    = onRx;
        gGlinkOwners[slot].ctx     = ctx;
    }
    glinkOwnerUnlock();
    if (slot < 0) return -28;
    return (gBattery && gBattery->isChannelUp()) ? 1 : 0;
}

extern "C" int opd2515_pmic_glink_send(const void *data, uint32_t len) {
    return gBattery ? gBattery->sendRaw(data, len) : -19;
}

extern "C" int opd2515_pmic_glink_is_up(void) {
    return (gBattery && gBattery->isChannelUp()) ? 1 : 0;
}

extern "C" void opd2515_battery_format_diag(char *buf, uint32_t bufSize) {
    if (!buf || !bufSize) return;
    glinkOwnerLock();
    const PollSnapshot s = gPollSnapshot;
    glinkOwnerUnlock();
    uint32_t depth, peak, full;
    opd2515_rproc_pmic_tx_stats(&depth, &peak, &full);
    const uint64_t now = nowMs();
    // No matching reply / finished cycle yet is distinct from a fresh one.
    const auto age = [now](uint64_t when) { return when ? static_cast<long long>(now - when) : -1LL; };
    snprintf(buf, bufSize,
             "up=%u cyc=%u cur=%u/%u infl=%u retry=%u scan=%u ok=%u err=%u to=%u "
             "sendErr=%u sendDrop=%u lastRc=%d lastOp=0x%x lastProp=%u ageMs=%lld finAgeMs=%lld "
             "rFire=%u reqFire=%u rxDrop=%u mis=%u recov=%u down=%u upC=%u tErr=%u "
             "txQ=%u/24 txQMax=%u txFull=%u reqArm=%u",
             s.up, s.cycles, s.cursor, kPollCount, s.inFlight, s.retryPending, s.scanning,
             s.rxOk, s.rxErr, s.timeouts, s.sendErr, s.sendDrop, s.lastSendRc, s.lastSendOp,
             s.lastSendProp, age(s.lastProgressMs), age(s.lastFinishMs), s.refreshFire, s.reqFire,
             __atomic_load_n(&rxDrop, __ATOMIC_RELAXED), s.rxMismatch, s.recoverStall,
             s.chanDownCnt, s.chanUpCnt, __atomic_load_n(&timerAddErr, __ATOMIC_RELAXED),
             depth, peak, full, s.reqArm);
}
#endif // OPD2515_BATTERY_POLL_HOST_TEST
