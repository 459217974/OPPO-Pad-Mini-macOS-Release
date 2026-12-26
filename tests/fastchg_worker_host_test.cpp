// SPDX-License-Identifier: BSD-2-Clause-Patent
// The charging thread itself, for hours: Opd2515FastChg.cpp as a whole, its loop, its sessions and its teardown, against a model of what is
// around it: the clock, the battery driver's loop as the thread notices it, the charger's firmware, both charge pumps with their watchdogs, the
// switch at D+/D-, four adapters and a computer. The other tests look at single rules; here is counted what comes out when they meet: how
// often a fault is repeated, at what voltage the charger ends up, who gives the input back, and that a computer is asked for nothing.
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <functional>
#include <vector>

#undef NDEBUG
#include <assert.h>

#include "../board/opd2515/package/Opd2515BatteryWatch.h"
#include "../board/opd2515/package/Opd2515PowerProto.h"
#include "../board/opd2515/package/Opd2515FastChgProto.h"
#include "../board/opd2515/package/Opd2515ChargeRules.h"
#include "../board/opd2515/package/Opd2515DpProto.h"
#include "../board/opd2515/package/Opd2515FastChg.h"
#include "../board/opd2515/package/Opd2515Usb.h"
#include "../board/opd2515/package/Opd2515Dp.h"

using namespace opd2515_fastchg;

static bool gSay = false;

// ---- The clock ----
static uint64_t gUs = 5000000ULL;
static uint64_t now() { return gUs / 1000ULL; }
static void tick();                       // every millisecond, whatever the thread is doing
static void pass(uint64_t us) {
    const uint64_t to = gUs + us;
    while (gUs / 1000ULL < to / 1000ULL) {     // a tick may take time itself: the console asks the firmware and waits
        gUs = (gUs / 1000ULL + 1ULL) * 1000ULL;
        tick();
    }
    if (gUs < to) gUs = to;
}

// ---- The world ----
enum Chip : unsigned { kMaster = 0u, kSlave, kSwitch, kChips };
enum Adapter : uint8_t { kPlain, kVooc, kPdFixed, kPdPps, kMac };   // plain: a wall charger that answers to nothing

// Where the charging thread may stand still: in any wait, while it waits for the firmware, setting up the slave pump, right before a pump goes on.
enum Where : uint8_t { kAnywhere, kAsking, kSlaveSetup, kBeforePump };

struct World {
    // The plug and the charger behind it
    Adapter  kind = kPlain;
    bool     in = true, vbus = true;        // the plug; VBUS
    uint32_t mv = 5000u, mvNext = 0u, mvMost = 5000u;
    bool     only5 = false;                 // its fixed profiles
    uint64_t mvAt = 0u, awayAt = 0u, backAt = 0u;
    uint32_t slowMs = 200u;                 // from being told a voltage to having it
    uint32_t awayAfterSession = 0u;         // ms: the adapter takes VBUS away for so long when a session is over
    uint32_t sessions = 0u, asked9 = 0u, falls = 0u, toPump = 0u;   // toPump: D+/D- put at the pump
    bool     sessionWas = false;
    int32_t  holdMa = 5000;                 // a plain charger: above this VBUS gives way, or
    bool     collapses = false;             // it switches off for 2 s
    bool     usbPort = false;               // a computer without PD: type 1
    int32_t  mostMa = 0;                    // the largest limit it had
    bool     weak = false;                  // the adapter gives 0.6 A, whatever it was asked for
    bool     drags = false;                 // it does not follow a lower current
    uint32_t ppsMv = 0u;

    // The battery
    int32_t  centiC = 3000, vbatMv = 3900;
    uint32_t soc = 40u;
    bool     tempOddUnderPumps = false;

    // "Is a charger there?" stays without an answer: in so many rounds from now on, and in every so many-th one
    uint32_t mute = 0u, muteEvery = 0u, rounds = 0u;

    // The firmware
    struct Msg { uint32_t prop; int32_t val; uint64_t at; };
    std::vector<Msg> answers;
    struct Said { uint32_t prop; int32_t val; uint64_t at; uint32_t mv; };
    std::vector<Said> said;                 // everything it was told
    int32_t  fw[128] = {};
    uint32_t answerMs = 20u;
    int32_t  refuse = -1;                   // it answers this property with an error
    uint32_t lose = kNoSetProp, loseTimes = 0u;   // this one gets lost on the way
    uint32_t getProp = 0u;
    uint64_t getAt = 0u, pdoAt = 0u;

    // The chips
    uint8_t  r[kChips][256] = {};
    uint64_t fedAt[2] = {};
    uint32_t enables = 0u, watchdogs = 0u;
    uint32_t enableMs = 0u;                 // so long did the pumps run
    bool     quiet = false;                 // the adapter says nothing any more
    uint8_t  odd = 0xffu;                   // its next question is this command
    uint32_t answered = 0u;                 // answers written to the pump's sender
    uint8_t  flag0f = 0u;                   // fault bits of register 0x0f, gone once they are read
    bool     deaf = false;                  // the pumps' status can no longer be read
    bool     stuck[2] = {};                 // this pump does not listen when it is told to stop; its own watchdog still works
    uint32_t bothOn = 0u;                   // the input was given back while a pump ran

    // The SuperVOOC adapter
    uint32_t step = 0u, frames = 0u;
    uint64_t frameAt = 0u;

    // The charging thread stands still, once, at the first opportunity from this time on
    uint64_t hangAt = 0u, hungAt = 0u;
    uint32_t hangMs = 0u;
    Where    hangWhere = kAnywhere;

    std::vector<std::pair<uint64_t, std::function<void()>>> plans;
};
static World W;
static bool gConsoleAsks = false;           // what runs now is not the charging thread
static void mayHang(Where where) {
    if (W.hangAt == 0u || now() < W.hangAt || gConsoleAsks || where != W.hangWhere) return;
    W.hangAt = 0u;
    W.hungAt = now();
    pass(W.hangMs * 1000ULL);
}
static void at(uint64_t ms, std::function<void()> f) { W.plans.push_back({ now() + ms, std::move(f) }); }

// The battery driver's loop: Opd2515Battery.cpp, as much of it as the thread notices.
struct Driver {
    uint64_t next = 0u;
    bool     dead = false;                                             // it reads nothing any more, but still sends
    bool     online = false, onlineKnown = false, tempOk = true;
    int32_t  vbusMv = 0, centiC = 3000, ibatMa = 0;
    uint64_t readAt = 0u;
    uint32_t fast = 0u, pumps = 0u, susp = 0u, limit = 0u;
    HandBack back = {};
    opd2515_charge::InputAsk input = {};
    uint32_t want = kNoSetProp, setSeq = 0u, getSeq = 0u, getProp = 0u, pdoSeq = 0u;
    int32_t  setRes = -1, getVal = 0;
};
static Driver D;

static bool pumpOn(unsigned c) { return (W.r[c][kScRegChgCtrl] & 0x80u) != 0u; }
static uint32_t pumpedMa() {                 // out of the adapter
    if (!pumpOn(kMaster) || !W.vbus) return 0u;
    if (W.kind == kVooc) return 2500u;
    if (W.drags) return 6500u;
    if (W.weak) return 600u;
    const uint32_t half = 2u * static_cast<uint32_t>(W.vbatMv);
    return W.mv > half ? (W.mv - half) * 10u : 0u;      // 100 mOhm
}

// ---- What the kernel gives ----
// Under names of its own: on a Mac the system's headers may know some of these already.
#undef __printflike
#undef NSEC_PER_MSEC
#undef KERN_SUCCESS
#undef THREAD_NULL
#undef USER_ADDR_NULL
#undef SYSCTL_OUT
#undef OID_AUTO
#undef SYSCTL_OID_VERSION
#undef CTLTYPE_INT
#undef CTLTYPE_STRING
#undef CTLFLAG_RW
#undef CTLFLAG_RD
#undef CTLFLAG_LOCKED
#undef CTLFLAG_OID2
#undef CTLFLAG_ANYBODY
#define mach_absolute_time modelTime
#define thread_t ModelThread
#define wait_result_t ModelWait
#define kern_return_t ModelReturn
#define user_addr_t ModelAddr
#define sysctl_oid ModelOid
#define sysctl_req ModelReq
#define __printflike(a, b) __attribute__((format(printf, a, b)))
struct IOLock { bool held; };
struct IOSimpleLock { bool held; };
static IOLock gLocks[4];
static IOSimpleLock gSimple;
static unsigned gLockCount = 0u;
static IOLock *IOLockAlloc() { assert(gLockCount < 4u); return &gLocks[gLockCount++]; }
static IOSimpleLock *IOSimpleLockAlloc() { return &gSimple; }
static void IOLockLock(IOLock *l) { assert(!l->held); l->held = true; }
static void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
static void IOSimpleLockLock(IOSimpleLock *l) { assert(!l->held); l->held = true; }
static void IOSimpleLockUnlock(IOSimpleLock *l) { assert(l->held); l->held = false; }
static void IOSleep(uint32_t ms) {
    mayHang(kAnywhere);
    if (gLocks[1].held) mayHang(kAsking);                              // gFc.soccpLock
    pass(ms * 1000ULL);
}
static void IODelay(uint32_t us) { mayHang(kAnywhere); pass(us); }
static uint64_t mach_absolute_time() { return gUs * 1000ULL; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }

typedef int thread_storage;
typedef thread_storage *thread_t;
typedef int wait_result_t;
typedef int kern_return_t;
static thread_storage gThread, gConsoleThread;
static unsigned gThreadsStarted = 0u;
constexpr int KERN_SUCCESS = 0;
#define THREAD_NULL nullptr
#define NSEC_PER_MSEC 1000000ULL
static kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *out) { gThreadsStarted++; *out = &gThread; return KERN_SUCCESS; }
static void thread_deallocate(thread_t) {}
static void thread_terminate(thread_t) {}
static thread_t current_thread() { return gConsoleAsks ? &gConsoleThread : &gThread; }

typedef uint64_t user_addr_t;
constexpr user_addr_t USER_ADDR_NULL = 0u;
struct sysctl_req { user_addr_t oldptr, newptr; };
struct sysctl_oid {
    void *oid_parent;
    int oid_number, oid_kind;
    const char *oid_name;
    int (*oid_handler)(struct sysctl_oid *, void *, int, struct sysctl_req *);
    const char *oid_fmt, *oid_descr;
    int oid_version;
};
static int sysctl__kern_children;
constexpr int OID_AUTO = -1, SYSCTL_OID_VERSION = 1, CTLTYPE_INT = 2, CTLTYPE_STRING = 3;
constexpr int CTLFLAG_RW = 0, CTLFLAG_RD = 0, CTLFLAG_LOCKED = 0, CTLFLAG_OID2 = 0, CTLFLAG_ANYBODY = 0;
static void sysctl_register_oid(sysctl_oid *) {}
static int sysctl_io_number(sysctl_req *, int, size_t, void *, int *) { return 0; }
static char gOut[4096];
static int SYSCTL_OUT(sysctl_req *, const void *p, size_t len) {
    if (p != nullptr) memcpy(gOut, p, len < sizeof(gOut) ? len : sizeof(gOut));
    return 0;
}
static bool PE_parse_boot_argn(const char *, void *, size_t) { return false; }

static char gConsole[256];
static void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
static void sm8845_usbcon_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gConsole, sizeof(gConsole), fmt, ap);
    va_end(ap);
    if (gSay) printf("    %8.3f %s\n", static_cast<double>(now()) / 1000.0, gConsole);
}
static void sm8845_usbcon_register_reset_hook(void (*)(void)) {}
static int opd2515_buttons_is_screen_off() { return 0; }
static uint8_t gPressure = 0u, gProfile = 0u;
static int32_t gDieDeciC = 500, gCaseDeciC = 300;
static uint8_t opd2515_thermal_get_pressure() { return gPressure; }
extern "C" uint8_t opd2515_thermal_get_heat(int32_t *die, int32_t *shell, uint8_t *profile) {
    *die = gDieDeciC;
    *shell = gCaseDeciC;
    *profile = gProfile;
    return gPressure;
}
static bool gDark = false;
static bool opd2515_sys_dark() { return gDark; }
extern "C" int opd2515_usb_is_host_active(void) { return 0; }
extern "C" int opd2515_usb_is_own_bus(void) { return 0; }
extern "C" int opd2515_usb_is_ufp_or_dp_active(void) { return 0; }
extern "C" int opd2515_dp_is_active(void) { return 0; }
extern "C" void opd2515_cmd_refuse(void) {}
// ---- The wires ----
struct Window {
    volatile uint8_t *va = nullptr;
    bool open(uint64_t, uint64_t) { static volatile uint8_t pin; va = &pin; return true; }
    void close() { va = nullptr; }
};
static uint32_t mmioRd32(volatile uint8_t *, uint64_t) {          // only the master pump's interrupt line, active low
    return W.r[kMaster][kScRegVoocFlag] != 0u ? 0u : 1u;
}

struct BbI2cBus {
    unsigned chip = kChips;
    bool active = false;
    bool begin(uint32_t sda, uint32_t, uint32_t = 5000u) {
        chip = sda == kGpioMasterSda ? kMaster : sda == kGpioSlaveSda ? kSlave : kSwitch;
        active = true;
        return true;
    }
    void end() { active = false; }
    uint8_t get(uint8_t reg) const {
        uint8_t *r = W.r[chip];
        if (chip == kSwitch) return reg == kWasRegDeviceId ? kWasIdWas4783 : reg == kWasRegSwStatus0 ? ((r[kWasRegSwSelect] & 0x80u) != 0u ? 0x0fu : 0x05u) : r[reg];
        if (reg == kScRegChgCtrl) W.fedAt[chip] = now();
        if (reg == kScRegDeviceId) return kScId8547D;
        if (reg == kScRegConvStat) return pumpOn(chip) ? 0x04u : 0x00u;
        if (reg == kScRegCtrl2Wdt) return r[reg];
        if (reg == 0x0fu && chip == kMaster) { const uint8_t v = W.flag0f; W.flag0f = 0u; return v; }
        if (reg >= kScRegAdcIbusHi && reg < kScRegAdcIbusHi + 10u) {
            const uint32_t ma = pumpedMa() / (pumpOn(kSlave) ? 2u : 1u);
            const uint32_t raw[5] = { (chip == kMaster || pumpOn(kSlave)) ? ma * 1000u / 1875u : 0u, (W.vbus ? W.mv : 0u) * 100u / 375u, (W.vbus ? W.mv : 0u) / 5u,
                                      static_cast<uint32_t>(W.vbatMv) * 100u / 125u, chip == kMaster ? static_cast<uint32_t>(W.vbatMv) * 100u / 125u : 5u };
            const uint32_t v = raw[(reg - kScRegAdcIbusHi) / 2u];
            return static_cast<uint8_t>(((reg - kScRegAdcIbusHi) & 1u) != 0u ? v : v >> 8);
        }
        const uint8_t v = r[reg];
        if (reg == kScRegVoocFlag) r[reg] = 0u;   // reading clears them
        return v;
    }
    int readReg8(uint8_t, uint8_t reg, uint8_t *out) const { pass(300u); *out = get(reg); return 0; }
    int readBlock(uint8_t, uint8_t reg, uint8_t *out, uint32_t len) const {
        pass(100u + 30u * len);
        if (W.deaf && reg == kScRegConvStat) return -1;
        for (uint32_t i = 0u; i < len; ++i) out[i] = get(static_cast<uint8_t>(reg + i));
        return 0;
    }
    int writeReg8(uint8_t, uint8_t reg, uint8_t val) const {
        pass(100u);
        if (chip == kSlave && pumpOn(kMaster) && !pumpOn(kSlave)) mayHang(kSlaveSetup);
        uint8_t *r = W.r[chip];
        if (chip != kSwitch && reg == kScRegChgCtrl) {
            if ((val & 0x80u) == 0u && pumpOn(chip) && W.stuck[chip]) return 0;
            if ((val & 0x80u) != 0u) mayHang(kBeforePump);
            if ((val & 0x40u) != 0u) val = 0u;                                       // reset
            if ((val & 0x80u) != 0u && W.fw[kPropIclOrSusp] != 0) W.bothOn++;
            if ((val & 0x80u) != 0u && !pumpOn(chip)) { W.enables++; W.fedAt[chip] = now(); }
        }
        if (chip == kMaster && reg == kScRegVoocCtrl && val == 0x81u) { W.step = 0u; W.frameAt = now() + 60u; }
        if (chip == kSwitch && reg == kWasRegSwSelect && (val & 0x80u) != 0u && (r[reg] & 0x80u) == 0u) W.toPump++;
        if (chip == kMaster && reg == kScRegVoocTxHi) W.answered++;
        r[reg] = val;
        return 0;
    }
    int writeReg16Pair(uint8_t a, uint8_t reg, uint8_t b0, uint8_t b1) const { (void)writeReg8(a, reg, b0); return writeReg8(a, static_cast<uint8_t>(reg + 1u), b1); }
};

// ---- What the battery driver offers ----
static void tell(uint32_t prop, int32_t val) {                    // a SET on its way to the firmware
    W.said.push_back({ prop, val, now(), W.vbus ? W.mv : 0u });
    if (prop == kPropIclOrSusp) opd2515_charge::inputSaid(D.input, val, true, now());
    if (prop == kPropIclOrSusp && val != 0 && (pumpOn(kMaster) || pumpOn(kSlave))) W.bothOn++;
    if (gSay) printf("    %8.3f   firmware <- %u = %d (VBUS %u mV)\n", static_cast<double>(now()) / 1000.0, prop, val, W.vbus ? W.mv : 0u);
    if (prop == kPropFixedPdMv && val > 5000) W.asked9++;
    if (prop == W.lose && W.loseTimes != 0u) { W.loseTimes--; return; }
    if (static_cast<int32_t>(prop) != W.refuse) {
        W.fw[prop] = val;
        if (prop == kPropIclOrSusp && W.kind == kPlain && val / 1000 > W.mostMa) W.mostMa = val / 1000;
        if (prop == kPropIclOrSusp && W.kind == kPlain && W.collapses && val / 1000 > W.holdMa && W.vbus) { W.awayAt = now() + 300u; W.backAt = now() + 2300u; }
        if (prop == kPropFixedPdMv && (W.kind == kPdFixed || W.kind == kPdPps) && W.vbus) { W.mvNext = static_cast<uint32_t>(val); W.mvAt = now() + W.slowMs; }
        if (prop == kPropPpsVoltMv) W.ppsMv = static_cast<uint32_t>(val);
        if (prop == kPropPpsCurrMa && W.kind == kPdPps && W.vbus) { W.mvNext = W.ppsMv; W.mvAt = now() + 50u; }
    }
    W.answers.push_back({ prop, val, now() + W.answerMs });
}
extern "C" int opd2515_battery_soccp_set(uint32_t prop, int32_t val) {
    tell(prop, val);
    return 0;
}
extern "C" uint32_t opd2515_battery_expect_set(uint32_t prop) { D.want = prop; return D.setSeq; }
extern "C" uint32_t opd2515_battery_input_is_off(void) { return opd2515_charge::inputIsOff(D.input) ? 1u : 0u; }
extern "C" int opd2515_battery_soccp_get_ro(uint32_t prop) { W.getProp = prop; W.getAt = now() + 8u; return 0; }
extern "C" int opd2515_battery_req_pdo_ro(void) { W.pdoAt = now() + 15u; return 0; }
extern "C" int opd2515_battery_get_soccp_last(uint32_t prop, int32_t *val, int32_t *res) {
    if (prop != D.getProp) return -1;
    *val = D.getVal;
    *res = 0;
    return 0;
}
extern "C" void opd2515_battery_get_soccp_seqs(uint32_t *get, uint32_t *set, int32_t *res, uint32_t *len, uint32_t *pdo) {
    if (get) *get = D.getSeq;
    if (set) *set = D.setSeq;
    if (res) *res = D.setRes;
    if (len) *len = 24u;
    if (pdo) *pdo = D.pdoSeq;
}
extern "C" int opd2515_battery_get_pdo_cache(uint32_t out[7], uint32_t *cnt, uint32_t *vmax, uint32_t *imax) {
    memset(out, 0, 7u * sizeof(*out));
    out[0] = (100u << 10) | 300u;                                          // 5 V 3 A
    out[1] = W.only5 ? 0u : (180u << 10) | 200u;                                          // 9 V 2 A
    if (W.kind == kMac) { *cnt = 1u; *vmax = 5000u; *imax = 3000u; out[1] = 0u; return 0; }
    if (W.kind == kPdPps) out[2] = (3u << 30) | (110u << 17) | (33u << 8) | 100u;   // 3.3..11 V 5 A
    *cnt = W.kind == kPdPps ? 3u : 2u;
    *vmax = 9000u;
    *imax = 3000u;
    return 0;
}
extern "C" void opd2515_battery_get_raw_status(int32_t *st, int32_t *type, uint32_t *mask) { *st = 1; *type = 0; *mask = 0u; }
extern "C" void opd2515_battery_set_fast_poll(uint32_t on) {
    if (D.fast != on && on != 0u) D.next = now() + 10u;
    D.fast = on;
}
extern "C" void opd2515_battery_set_fastchg_info(uint32_t, uint32_t, uint32_t) {}
extern "C" void opd2515_battery_set_pumps(uint32_t on) { D.pumps = on; }
extern "C" uint32_t opd2515_battery_get_chg_limit_paused(void) { return D.limit; }
extern "C" int opd2515_battery_get_soccp_temp(int32_t *out) { *out = D.centiC; return 0; }
extern "C" void opd2515_battery_get_sample(opd2515_watch::BatterySample *out) {
    opd2515_watch::BatterySample &w = *out;
    w = {};
    w.up = true;
    w.tempOk = D.tempOk;
    for (uint32_t &age : w.ageMs) age = D.readAt == 0u ? opd2515_watch::kNever : static_cast<uint32_t>(now() - D.readAt);
    w.socPct = W.soc;
    w.vbatMv = W.vbatMv;
    w.ibatMa = D.ibatMa;
    w.centiC = w.oemCentiC = D.centiC;
    w.vbusMv = D.vbusMv;
    w.vbusAgeMs = w.ageMs[0];
}
extern "C" void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *t) {
    *t = {};
    t->up = t->valid = t->tempValid = 1u;
    t->onlineValid = D.onlineKnown ? 1u : 0u;
    t->usbOnline = D.onlineKnown && D.online ? 1u : 0u;
    t->socPct = static_cast<uint8_t>(W.soc);
    t->vbatMv = W.vbatMv;
    t->ibatMa = D.ibatMa;
    t->batCentiC = D.centiC;
    t->vbusMv = D.vbusMv;
    t->chgSusp = static_cast<uint8_t>(D.susp);
}

#define OPD2515_FASTCHG_HOST_TEST
#include "../board/opd2515/package/Opd2515FastChg.cpp"
#undef OPD2515_FASTCHG_HOST_TEST

// ---- One millisecond of the world ----
static void driverRound() {                                     // onRefresh and one cycle of questions
    if (!D.dead) {
        D.readAt = now();
        D.centiC = W.centiC;
        D.tempOk = !(W.tempOddUnderPumps && D.pumps != 0u);
        D.ibatMa = pumpedMa() != 0u ? static_cast<int32_t>(2u * pumpedMa()) : (W.vbus && W.fw[kPropIclOrSusp] != 0) ? 1500 : -500;
        W.rounds++;
        D.onlineKnown = W.mute == 0u && (W.muteEvery == 0u || W.rounds % W.muteEvery != 0u);
        if (W.mute != 0u) W.mute--;
        if (D.onlineKnown) D.online = W.vbus;
        D.vbusMv = W.vbus ? static_cast<int32_t>(W.mv) : 0;
        if (W.vbus && W.kind == kPlain && W.fw[kPropIclOrSusp] / 1000 > W.holdMa) D.vbusMv = 4300;
    }
    if (const uint32_t what = opd2515_fastchg_watch()) {
        D.back = {};
        D.back.due = true;
        D.back.raised = what > 1u;
        D.pumps = D.fast = 0u;
    }
    const HandBackStep step = handBackStep(D.back, D.vbusMv, D.readAt, now());
    if (step == kHandBackTell) {
        tell(kPropCpWorkStart, 0);
        if (D.back.raised) tell(kPropFixedPdMv, 5000);
    } else if (step == kHandBackInput && D.susp == 0u) {
        tell(kPropIclOrSusp, -1);
    }
    D.next = now() + (D.fast != 0u || D.back.due ? 500u : 5000u);
}

static void answered(const World::Msg &m) {
    if (m.prop == kPropIclOrSusp) opd2515_charge::inputAnswered(D.input, static_cast<int32_t>(m.prop) == W.refuse ? -22 : 0);
    if (!setAnswerFor(D.want, m.prop, false)) return;
    D.setRes = static_cast<int32_t>(m.prop) == W.refuse ? -22 : 0;
    D.want = kNoSetProp;
    D.setSeq++;
}

static void firmware() {
    for (size_t i = 0u; i < W.answers.size();) {
        if (now() < W.answers[i].at) { ++i; continue; }
        const World::Msg m = W.answers[i];
        W.answers.erase(W.answers.begin() + static_cast<ptrdiff_t>(i));
        answered(m);
    }
    if (W.getAt != 0u && now() >= W.getAt) {
        W.getAt = 0u;
        const bool pd = W.kind == kPdFixed || W.kind == kPdPps;
        D.getProp = W.getProp;
        D.getVal = W.getProp == kPropChgType ? (!W.vbus ? 0 : pd ? 6 : W.kind == kMac ? 17 : W.usbPort ? 1 : 2) : W.getProp < 128u ? W.fw[W.getProp] : 0;
        D.getSeq++;
    }
    if (W.pdoAt != 0u && now() >= W.pdoAt) { W.pdoAt = 0u; D.pdoSeq++; }
}

static void charger() {
    if (W.awayAt != 0u && now() >= W.awayAt) {
        W.awayAt = 0u;
        W.vbus = false;
        W.falls++;
        W.mv = 5000u;
        W.mvNext = 0u;
        if (W.kind == kPlain) W.fw[kPropIclOrSusp] = 500000;               // forgotten with VBUS
        D.next = now() + 20u;                                              // the firmware tells of it
    }
    if (W.backAt != 0u && now() >= W.backAt) {
        W.backAt = 0u;
        W.vbus = W.in;
        D.next = now() + 20u;
    }
    if (W.mvNext != 0u && now() >= W.mvAt) {
        W.mv = W.mvNext;
        if (W.mv > W.mvMost) W.mvMost = W.mv;
        W.mvNext = 0u;
    }
    // A session, as the adapter sees it: D+/D- go to the pump and come back.
    const bool session = gFc.sessionActive != 0u;
    if (session && !W.sessionWas) W.sessions++;
    if (!session && W.sessionWas) {
        if (W.kind != kPdPps) W.mv = 5000u;
        if (W.awayAfterSession != 0u && W.vbus) { W.awayAt = now() + 300u; W.backAt = W.awayAt + W.awayAfterSession; }
    }
    W.sessionWas = session;
}

static void pumps() {
    if (pumpOn(kMaster) || pumpOn(kSlave)) W.enableMs++;
    for (unsigned c = kMaster; c <= kSlave; ++c) {
        if (!pumpOn(c) || (W.r[c][kScRegCtrl2Wdt] & 7u) != 3u || now() - W.fedAt[c] <= 1000u) continue;
        W.r[c][kScRegChgCtrl] &= 0x7fu;                                     // their own watchdog, 1 s
        W.watchdogs++;
    }
}

// The questions of an OPPO adapter up to charging, then one for the battery's voltage every 46 ms.
static uint8_t voocQuestion() {
    const auto frame = [](unsigned m) { return static_cast<uint8_t>((4u << 5) | ((m & 15u) << 1)); };
    if (W.odd != 0xffu) { const uint8_t m = W.odd; W.odd = 0xffu; return frame(m); }
    const uint32_t s = W.step++;
    if (s == 0u) return frame(4u);
    if (s == 1u) return frame(12u);
    if (s == 2u) return frame(0u);
    if (s <= 6u) return frame(gFc.fsm.codeIdLocal >> (4u * (6u - s)));     // its half of the identification
    if (s == 7u) return frame(5u);
    if (s <= 9u) return frame(s == 8u ? 2u : 4u);                          // model 0x24
    if (s == 10u) return frame(13u);
    if (s <= 16u) return frame(1u);
    if (s == 17u) return frame(4u);
    if (s == 18u) { W.mv = 2u * static_cast<uint32_t>(W.vbatMv) + 150u; return frame(2u); }
    if (!pumpOn(kMaster)) return frame(2u);
    return (gFc.fsm.sentCurrLevel == 0u || gFc.fsm.adjustState == 1u) ? frame(3u) : frame(1u);
}
static void vooc() {
    uint8_t *r = W.r[kMaster];
    if (W.kind != kVooc || W.quiet || !W.vbus || r[kScRegVoocCtrl] != 0x81u || (W.r[kSwitch][kWasRegSwSelect] & 0x80u) == 0u || now() < W.frameAt) return;
    W.frameAt = now() + 46u;
    W.frames++;
    r[kScRegVoocRxData] = voocQuestion();
    r[kScRegVoocFlag] = kVoocFlagRxStart | kVoocFlagRxDone;
}

static void tick() {
    for (size_t i = 0u; i < W.plans.size();) {
        if (now() < W.plans[i].first) { ++i; continue; }
        const std::function<void()> f = W.plans[i].second;
        W.plans.erase(W.plans.begin() + static_cast<ptrdiff_t>(i));
        f();
    }
    charger();
    pumps();
    vooc();
    firmware();
    if (now() >= D.next) driverRound();
}

// ---- The tests ----
static uint32_t gGuards = 1u;
static void begin(Adapter kind) {
    pass(1000000u);
    W = World{};
    D = Driver{};
    gFc = FastChgState{};
    gDark = false;
    gLockCount = 0u;
    W.kind = kind;
    W.r[kSwitch][kWasRegSwEnable] = kWasEnDefault;
    W.r[kSwitch][kWasRegSwSelect] = kWasSelUsb;
    W.fw[kPropIclOrSusp] = -1;
    opd2515_fastchg_init();
    opd2515_fastchg_switch_set(kOpdChargeGuards, gGuards);
}
// The thread runs so long. The end is the ordinary one: fast charging is switched off.
static uint32_t gSilence = 0u;                                          // the longest one of a healthy thread with the input off
static uint32_t gFaults = 0u;                                          // counted during the run
static void run(uint64_t seconds) {
    setArmedLevel(61u);
    static uint32_t gFaultsAtEnd;
    at(seconds * 1000u, [] { gFaultsAtEnd = gFc.rest.times + gFc.ppsFailStreak; setArmedLevel(0u); });   // which starts the count anew
    svoocWorkerEntry(nullptr, 0);
    gFaults = gFaultsAtEnd;
    pass(3000000u);                                                        // the battery driver does its part
    if (W.hungAt == 0u && gFc.quiet.most > gSilence) gSilence = gFc.quiet.most;
    if (gSay) printf("%.*s\n  -- %u sessions, 9 V asked for %u times, VBUS away %u times\n", static_cast<int>(gFc.traceLen), gFc.traceBuf, W.sessions, W.asked9, W.falls);
}
static bool logHas(const char *what) {
    static char log[kTraceCap + 1u];
    memcpy(log, gFc.traceBuf, gFc.traceLen);
    log[gFc.traceLen] = '\0';
    return strstr(log, what) != nullptr;
}

// Counts are all compared before the test ends: they belong together.
static unsigned gWrong = 0u;
static void same(const char *what, uint32_t got, uint32_t want) {
    if (got == want) return;
    gWrong++;
    printf("%s: %u, wanted %u\n", what, got, want);
}

// Everything in order: the model's adapters get the thread to charge, and it stops when told.
static void testCharges() {
    begin(kVooc);
    uint32_t ma = 0u;
    at(1500u, [] { assert(!gFc.ucpOn); });
    at(60000u, [&] { ma = pumpedMa(); assert(gFc.ucpOn && (W.r[kMaster][kScRegIbusOcp] & 0x80u) == 0u && (W.r[kMaster][kScRegSsTimeout] & 0xe0u) == 0xe0u); });
    run(90);
    assert(W.sessions == 1u && ma >= 2000u && W.watchdogs == 0u && gFaults == 0u);
    assert(W.fw[kPropIclOrSusp] == -1 && W.fw[kPropCpWorkStart] == 0 && !pumpOn(kMaster) && !pumpOn(kSlave));
    assert((W.r[kSwitch][kWasRegSwSelect] & 0x80u) == 0u && logHas("worker exited"));

    begin(kPdPps);
    ma = 0u;
    at(60000u, [&] { ma = pumpedMa(); });
    run(90);
    assert(W.sessions == 1u && ma >= 2000u && W.watchdogs == 0u && W.mv == 5000u && W.fw[kPropIclOrSusp] == -1);

    begin(kPdFixed);
    uint32_t mv = 0u;
    int32_t icl = 0;
    at(60000u, [&] { mv = W.mv; icl = W.fw[kPropIclOrSusp]; });
    run(90);
    assert(W.asked9 == 1u && mv == 9000u && icl == 1500000 && W.mv == 5000u);  // fixed 9 V: 13.5 W (kPd9vMaxMa)
}

// A computer: D+/D- stay with USB, no voltage is asked for, the input is neither taken nor given back, and its limit stays within the offer.
static void testComputer() {
    for (unsigned i = 0u; i < 3u; ++i) {
        begin(kMac);
        if (i == 1u) W.fw[kPropIclOrSusp] = 500000;                      // what the firmware starts with
        if (i == 2u) W.r[kSwitch][kWasRegSwSelect] = 0xe0u;             // left by a kernel that died; nothing is touched while it is a computer
        const uint8_t en = W.r[kSwitch][kWasRegSwEnable];
        run(300);
        same("sessions with a computer", W.sessions, 0u);
        same("D+/D- taken from a computer", W.toPump, 0u);
        same("the switch", W.r[kSwitch][kWasRegSwSelect], i == 2u ? 0xe0u : kWasSelUsb);
        same("its other half", W.r[kSwitch][kWasRegSwEnable], en);
        for (const World::Said &s : W.said) {
            assert(s.prop != kPropFixedPdMv && s.prop != kPropPpsVoltMv && s.prop != kPropCpWorkStart);
            assert(s.prop != kPropIclOrSusp || (s.val > 0 && s.val <= 3000000));
        }
    }
    // A charger at 9 V is pulled and a computer comes at once: what was agreed with the charger is forgotten, not undone.
    begin(kPdFixed);
    size_t from = 0u;
    at(20000u, [&] { assert(W.mv == 9000u); W.in = W.vbus = false; W.mv = 5000u; D.next = now(); });
    at(23000u, [&] { W.kind = kMac; W.in = W.vbus = true; D.next = now(); from = W.said.size(); });
    run(60);
    for (size_t i = from; i < W.said.size(); ++i) assert(W.said[i].prop != kPropFixedPdMv && (W.said[i].prop != kPropIclOrSusp || W.said[i].val > 0));
}

// A fault is repeated only so often while the plug stays in.
static void testFaultsAreCounted() {
    // The battery's temperature makes no sense as soon as the pumps run.
    begin(kVooc);
    W.tempOddUnderPumps = true;
    run(3600);
    same("sessions with an odd temperature, in an hour", W.sessions, opd2515_watch::kRestTimes);
    assert(W.fw[kPropIclOrSusp] == -1);
    begin(kPdPps);
    W.tempOddUnderPumps = true;
    run(3600);
    same("PPS sessions with an odd temperature, in an hour", W.sessions, opd2515_watch::kRestTimes);

    // A wall charger that does not know SuperVOOC.
    begin(kPlain);
    run(3600);
    same("sessions with a charger that answers nothing, in an hour", W.sessions, kMaxNoHandshakeRetries);

    // Nobody reads the battery any more: the session ends once the values are five seconds old, and none begins.
    const Adapter both[] = { kVooc, kPdPps };
    for (const Adapter kind : both) {
        begin(kind);
        uint32_t on = 1u;
        at(20000u, [&] { assert(pumpOn(kMaster)); D.dead = true; });
        at(27000u, [&] { on = pumpOn(kMaster) || pumpOn(kSlave) || W.fw[kPropIclOrSusp] == 0 ? 1u : 0u; });
        run(600);
        same("charging on old values", on, 0u);
        assert(logHas("teardown: battery-data"));
    }
    // The pump runs, but does not answer any more. Its status must not count as the last good one.
    begin(kPdPps);
    uint32_t on = 1u;
    at(20000u, [&] { assert(pumpOn(kMaster)); W.deaf = true; });
    at(23000u, [&] { on = pumpOn(kMaster) ? 1u : 0u; });
    run(30);
    same("a pump that cannot be read", on, 0u);
    assert(logHas("pps-not-switching") && W.fw[kPropIclOrSusp] == -1);
}

// The firmware leaves the question for the charger unanswered now and then. That is no unplug: faults stay counted, a voltage that has to come
// down is not forgotten, a session goes on. An answer that nothing is there is one.
static void testUnanswered() {
    begin(kPdPps);
    W.tempOddUnderPumps = true;
    W.muteEvery = 4u;
    run(3600);
    same("PPS sessions with an odd temperature and lost answers, in an hour", W.sessions, opd2515_watch::kRestTimes);
    begin(kPdPps);
    W.tempOddUnderPumps = true;
    at(1000000u, [] { W.in = W.vbus = false; W.mv = 5000u; });
    at(1010000u, [] { W.in = W.vbus = true; });
    run(3600);
    same("and once more after a real unplug", W.sessions, 2u * opd2515_watch::kRestTimes);

    // 9 V and too hot for it. The way down gets lost twice; the question in between, or all of them from there on.
    const uint32_t mutes[] = { 1u, 1000u };
    for (const uint32_t n : mutes) {
        begin(kPdFixed);
        uint32_t down = 0u;
        at(30000u, [] { assert(W.mv == 9000u); W.centiC = 4600; W.lose = kPropFixedPdMv; W.loseTimes = 2u; D.next = now(); });
        at(30600u, [&] { assert(W.loseTimes == 1u); W.mute = n; D.next = now(); });
        at(40000u, [&] { down = W.mv; });
        run(60);
        same("back to 5 V, lost answers", down, 5000u);
    }

    begin(kPdPps);
    uint32_t ma = 0u;
    at(30000u, [] { assert(pumpOn(kMaster)); W.mute = 1u; });
    at(60000u, [&] { ma = pumpedMa(); });
    run(90);
    same("PPS sessions with one lost answer", W.sessions, 1u);
    assert(ma >= 2000u && !logHas("teardown: unplugged"));
    // Never an answer at all: nobody knows that a charger is there, nor that none is.
    begin(kPdPps);
    W.mute = 1000u;
    W.r[kSwitch][kWasRegSwSelect] = 0xe0u;
    run(60);
    same("told without knowing", static_cast<uint32_t>(W.said.size()), 0u);
    same("the switch without knowing", W.r[kSwitch][kWasRegSwSelect], 0xe0u);
}

// The firmware does what it is told at once, but its answer takes longer than the thread waits. What was asked for counts all the same: the
// voltage has to come down again when something gets hot.
static void testLateAnswers() {
    const uint32_t late[4] = { 20u, 350u, 1200u, 2400u };
    for (uint32_t ms : late) {
        begin(kPdFixed);
        W.answerMs = ms;
        uint32_t up = 0u, down = 0u;
        at(30000u, [&] { up = W.mv; W.centiC = 4600; });                // too hot for more than 5 V
        at(60000u, [&] { down = W.mv; });
        run(70);
        same("9 V", up, 9000u);
        same("back to 5 V because of a hot battery", down, 5000u);
    }
    // PPS: the adapter is at 8 V when the thread gives up, and the way back gets lost three times.
    begin(kPdPps);
    W.answerMs = 1200u;
    W.lose = kPropFixedPdMv;
    W.loseTimes = 3u;
    W.only5 = true;                                                     // no 9 V afterwards that would hide it
    uint32_t end = 0u;
    at(30000u, [&] { end = W.mv; });
    run(40);
    assert(W.mvMost > 7000u && W.loseTimes == 0u);
    same("after PPS without answers", end, 5000u);
    // The end of the thread: the way back gets lost twice.
    begin(kPdFixed);
    at(19900u, [] { assert(W.mv == 9000u); W.lose = kPropFixedPdMv; W.loseTimes = 2u; });
    run(20);
    same("5 V at the end", W.mv, 5000u);
    // The input comes back only at the third try.
    begin(kVooc);
    at(20000u, [] { W.lose = kPropIclOrSusp; W.loseTimes = 2u; W.tempOddUnderPumps = true; });
    int32_t icl = 0;
    at(27000u, [&] { icl = W.fw[kPropIclOrSusp]; });
    run(30);
    assert(icl == -1 && logHas("input back NOT CONFIRMED"));
}

// At the end of a session the firmware has to know that the pumps are over, before the charger's input comes back.
static void testPumpsAreOver() {
    for (uint32_t lost = 0u; lost < 3u; ++lost) {
        begin(kVooc);
        size_t from = 0u;
        at(15000u, [&] { W.lose = kPropCpWorkStart; W.loseTimes = lost; from = W.said.size(); });
        run(16);
        uint32_t told = 0u, input = 0u, toldFirst = 0u;
        for (size_t i = from; i < W.said.size(); ++i) {
            if (W.said[i].prop == kPropCpWorkStart && W.said[i].val == 0) told++;
            if (W.said[i].prop == kPropIclOrSusp && W.said[i].val != 0 && input++ == 0u) toldFirst = told;
        }
        same("told that the pumps are over", told, lost == 0u ? 1u : 2u);
        same("before the input came back", toldFirst, told);
        same("the firmware believes that they work", static_cast<uint32_t>(W.fw[kPropCpWorkStart]), lost < 2u ? 0u : 1u);
        same("the input is on", input, 1u);
        assert(logHas("cpWorkStart=0 NOT CONFIRMED") == (lost == 2u));
    }
}

// Switched off while the thread is still finding out what is plugged in: no pump starts any more.
static void testOffIsOff() {
    unsigned before = 0u;
    for (uint32_t ms = 0u; ms < 1500u; ms += 13u) {
        begin(kVooc);
        uint32_t had = 0u, pumps = 0u;
        at(ms, [&] { setArmedLevel(0u); had = W.sessions; pumps = W.enables; });
        run(3);
        same("pumps after fast charging was switched off", W.enables, pumps);
        assert(W.fw[kPropIclOrSusp] == -1);
        before += had == 0u ? 1u : 0u;
    }
    assert(before > 1u && before < 100u);
}

// The system goes to sleep in a session: that ends and the input is back before the CPUs stop. A dark wake begins none, the user's wake does.
static void testSleep() {
    const Adapter both[] = { kVooc, kPdPps };
    for (const Adapter kind : both) {
        begin(kind);
        uint32_t dark = 9u;
        at(20000u, [&] {
            assert(gFc.sessionActive == 1u && pumpOn(kMaster) && W.fw[kPropIclOrSusp] == 0);
            gDark = true;                                              // the capability goes first
        });
        at(26000u, [&] {
            assert(gFc.sessionActive == 0u && !pumpOn(kMaster) && !pumpOn(kSlave) && W.fw[kPropIclOrSusp] != 0 && W.mv == 5000u);
            const uint64_t t = now();
            assert(opd2515_fastchg_sleep(1) == 0 && now() == t);
        });
        at(40000u, [&] { (void)opd2515_fastchg_sleep(0); });
        at(100000u, [&] { dark = W.sessions; gDark = false; });
        uint32_t ma = 0u;
        at(130000u, [&] { ma = pumpedMa(); });
        run(140);
        same("sessions in a dark wake", dark, 1u);
        same("sessions in all", W.sessions, 2u);
        assert(ma >= 2000u && gFaults == 0u);
    }
    // At any moment of a beginning session.
    for (uint32_t ms = 100u; ms < 6000u; ms += 97u) {
        begin((ms & 1u) != 0u ? kVooc : kPdPps);
        at(ms, [] { gFc.asleep = 1u; });
        at(ms + 5000u, [] { same("a session in a sleep", gFc.sessionActive, 0u); assert(!pumpOn(kMaster) && W.fw[kPropIclOrSusp] != 0); });
        run(15);
        same("counted as a fault", gFaults, 0u);
    }
    // 9 V are not asked for in a dark wake.
    begin(kPdFixed);
    gDark = true;
    run(60);
    same("9 V in a dark wake", W.asked9, 0u);
    // But the input gets its limit, and 9 V come with the user's wake, before the limit for them: 13.5 W (kPd9vMaxMa).
    begin(kPdFixed);
    gDark = true;
    W.fw[kPropIclOrSusp] = 500000;
    int32_t icl = 0;
    uint32_t nines = 1u, mv = 0u;
    size_t from = 0u;
    at(20000u, [&] { icl = W.fw[kPropIclOrSusp]; nines = W.asked9; from = W.said.size(); gDark = false; });
    at(30000u, [&] { mv = W.mv; });
    run(40);
    same("the input's limit in a dark wake", static_cast<uint32_t>(icl), 2000000u);
    same("9 V before the user's wake", nines, 0u);
    same("9 V after it", mv, 9000u);
    size_t up = 0u, lim = 0u;
    for (size_t i = from; i < W.said.size(); ++i) {
        if (W.said[i].prop == kPropFixedPdMv && W.said[i].val == 9000 && up == 0u) up = i + 1u;
        if (W.said[i].prop == kPropIclOrSusp && W.said[i].val == 1500000 && lim == 0u) lim = i + 1u;
    }
    assert(up != 0u && up < lim);
}

// Somebody switches the charger's input off: the session ends, and the input stays off until he switches it on again.
static void testSuspended() {
    const Adapter all[] = { kVooc, kPdPps };
    for (const Adapter kind : all) {
        begin(kind);
        size_t from = 0u;
        at(20000u, [&] { D.susp = 1u; W.fw[kPropIclOrSusp] = 0; from = W.said.size(); });
        run(120);
        same("sessions around a switched-off input", W.sessions, 1u);
        for (size_t i = from; i < W.said.size(); ++i) assert(W.said[i].prop != kPropIclOrSusp);
        assert(!pumpOn(kMaster) && W.fw[kPropIclOrSusp] == 0);
    }
}

// An adapter that keeps its current although it was told less.
static void testTooMuch() {
    begin(kPdPps);
    uint32_t on = 1u;
    at(20000u, [] { W.drags = true; });
    at(40000u, [&] { on = pumpOn(kMaster) ? 1u : 0u; });
    run(45);
    same("pumps with too much current", on, 0u);
    assert(logHas("teardown: pps-over-current") && gFaults == 1u && W.fw[kPropIclOrSusp] != 0);
}

// The kernel before this one died in a session: the switch keeps its position through the restart.
static void testRouteAtStart() {
    begin(kPlain);
    W.vbus = W.in = false;
    W.r[kSwitch][kWasRegSwSelect] = 0xe0u;                             // D+/D- at the pump, and DisplayPort's own bits, which stay
    uint8_t sel = 0u;
    at(1500u, [&] { sel = W.r[kSwitch][kWasRegSwSelect]; });
    run(2);
    same("the switch, D+/D- back at USB", sel, 0x60u | kWasSelUsb);
    assert(logHas("D+/D- were left at the pump: back to USB"));
    begin(kPlain);                                                     // as usual: nothing is written
    W.vbus = W.in = false;
    W.r[kSwitch][kWasRegSwEnable] = 0x55u;
    run(2);
    same("a switch that is right is left alone", W.r[kSwitch][kWasRegSwEnable], 0x55u);
    assert(!logHas("D+/D-"));
}

// The kernel before this one died in a session: pumps, says the firmware, the charger is at 9 V, the input is off.
static void testAfterADeadKernel() {
    const uint32_t slow[3] = { 200u, 1200u, 5000u };
    for (uint32_t ms : slow) {
        begin(kPdFixed);
        W.fw[kPropCpWorkStart] = 1;
        W.fw[kPropIclOrSusp] = 0;
        W.mv = 9000u;
        W.slowMs = ms;
        run(20);
        size_t pumps = 0u, down = 0u, input = 0u, up = 0u;             // where in the list of what the firmware was told, first time
        for (size_t i = W.said.size(); i-- > 0u;) {
            const World::Said &s = W.said[i];
            if (s.prop == kPropCpWorkStart && s.val == 0) pumps = i + 1u;
            if (s.prop == kPropFixedPdMv && s.val == 5000) down = i + 1u;
            if (s.prop == kPropFixedPdMv && s.val == 9000) up = i + 1u;
            if (s.prop == kPropIclOrSusp && s.val != 0) input = i + 1u;
        }
        assert(pumps != 0u && pumps < down && down < input && input < up);   // and 9 V are agreed only then
        const World::Said &first = W.said[input - 1u];
        const uint64_t waited = first.at - W.said[down - 1u].at;
        assert(ms > 2000u ? waited >= 2000u && waited <= 2300u : first.mv == 5000u && waited <= ms + 700u);
        assert(W.fw[kPropIclOrSusp] == -1 && W.fw[kPropCpWorkStart] == 0);
    }
    // Any other wall charger is asked for no voltage, an input that is on is left alone, and one that a person has switched off too.
    for (unsigned i = 0u; i < 3u; ++i) {
        begin(kPlain);
        W.fw[kPropIclOrSusp] = i == 1u ? 500000 : 0;
        D.susp = i == 2u ? 1u : 0u;
        run(20);
        for (const World::Said &s : W.said) assert(s.prop != kPropFixedPdMv);
        same("the input after a dead kernel", static_cast<uint32_t>(W.fw[kPropIclOrSusp]), i == 0u ? ~0u : i == 1u ? 500000u : 0u);
    }
}

// The charging thread stands still in the middle of a session. The battery driver finds out and takes the charger back, in the order in which a
// session ends; the thread, should it come back, begins nothing any more.
struct Hang { const char *what; Adapter kind; uint32_t at, ms; Where where; };
static void hangs(const Hang &h) {
    begin(h.kind);
    gFc.rescue = 1u;
    W.hangAt = now() + h.at;
    W.hangMs = h.ms;
    W.hangWhere = h.where;
    uint32_t enables = 0u, sessions = 0u, enableMs = 0u, pumpsAfter = 1u;
    size_t from = 0u;
    at(h.at + 7000u, [&] {                                             // the pumps have looked after themselves by now
        enables = W.enables; sessions = W.sessions; from = W.said.size(); enableMs = W.enableMs;
        pumpsAfter = pumpOn(kMaster) || pumpOn(kSlave) ? 1u : 0u;
        same(h.what, gFc.inputHeld, 1u);
        assert(W.hungAt != 0u && W.fw[kPropIclOrSusp] == 0 && W.fw[kPropCpWorkStart] == 1);
        assert(h.where != kAsking || gFc.soccpLock->held);
    });
    uint32_t again = 0u;
    for (uint32_t s = 14u; s < h.ms / 1000u; s += 3u) {                // somebody reads the diagnosis meanwhile, and does not get stuck
        at(h.at + 1000u * s, [&] {
            if (gFc.revoked == 0u) return;
            gConsoleAsks = true;
            const uint64_t t = now();
            sysctl_req req = { 1u, 0u };
            assert(sysctlFastChgDiag(nullptr, nullptr, 0, &req) == 0 && now() - t < 100u);
            again += strstr(gOut, "revoked=1") != nullptr ? 1u : 0u;
            gConsoleAsks = false;
        });
    }
    const unsigned started = gThreadsStarted;
    run((h.at + h.ms) / 1000u + 60u);
    setArmedLevel(0u);
    setArmedLevel(61u);
    pass(60000000u);
    same(h.what, pumpsAfter, 0u);
    size_t pumps = 0u, down = 0u, input = 0u;
    for (size_t i = from; i < W.said.size(); ++i) {
        const World::Said &s = W.said[i];
        if (s.prop == kPropCpWorkStart && s.val == 0 && pumps == 0u) pumps = i + 1u;
        if (s.prop == kPropFixedPdMv && s.val == 5000 && down == 0u) down = i + 1u;
        if (s.prop == kPropIclOrSusp && s.val != 0 && input == 0u) input = i + 1u;
        assert(s.prop != kPropCpWorkStart || s.val == 0);
        assert(s.prop != kPropFixedPdMv || s.val == 5000);
        assert(s.prop != kPropPpsVoltMv);
        assert(s.prop != kPropIclOrSusp || s.val != 0);                // and it is not taken away again
    }
    assert(pumps != 0u && pumps < input && (h.kind != kPdPps ? down == 0u : pumps < down && down < input));
    const uint64_t noticed = W.said[pumps - 1u].at - W.hungAt, back = W.said[input - 1u].at - W.said[pumps - 1u].at;
    if (noticed < 10000u || noticed > 12500u || back > 2600u || (h.kind == kPdPps && W.said[input - 1u].mv > 6000u && back < 2000u)) {
        gWrong++;
        printf("%s: noticed after %u ms, input back after %u ms at %u mV\n", h.what, static_cast<unsigned>(noticed), static_cast<unsigned>(back), W.said[input - 1u].mv);
    }
    // The thread has come back.
    assert(logHas("THE CHARGING THREAD HANGS") && logHas("worker exited") && logHas("nothing until a restart"));
    same(h.what, W.sessions, sessions);
    same(h.what, gThreadsStarted, started + 1u);
    assert(!pumpOn(kMaster) && !pumpOn(kSlave) && (W.r[kSwitch][kWasRegSwSelect] & 0x80u) == 0u);
    assert(W.fw[kPropIclOrSusp] == -1 && W.fw[kPropCpWorkStart] == 0 && gFc.inputHeld == 0u);
    if (h.where == kBeforePump) assert(W.enables <= enables + 1u && W.enableMs <= enableMs + 2u);   // it was about to do just that
    else assert(W.enables == enables && W.enableMs == enableMs);
    assert(again >= 3u);
}
static void testHangs() {
    const Hang all[] = {
        { "hangs in SuperVOOC", kVooc, 20000u, 60000u, kAnywhere },
        { "hangs in PPS", kPdPps, 20000u, 60000u, kAnywhere },
        { "hangs in PPS, asking the firmware", kPdPps, 20000u, 60000u, kAsking },
        { "hangs before the master pump, SuperVOOC", kVooc, 1u, 30000u, kBeforePump },
        { "hangs before the master pump, PPS", kPdPps, 1u, 30000u, kBeforePump },
        { "hangs before the slave pump, PPS", kPdPps, 1u, 30000u, kSlaveSetup },
    };
    for (const Hang &h : all) hangs(h);
    // Nine seconds: the thread goes on.
    begin(kVooc);
    gFc.rescue = 1u;
    W.hangAt = now() + 20000u;
    W.hangMs = 9000u;
    run(60);
    same("after nine seconds", gFc.revoked + gFc.hangs, 0u);
    same("sessions after nine seconds", W.sessions, 2u);
    // Nothing is held: nobody waits for the thread.
    begin(kPlain);
    gFc.rescue = 1u;
    W.hangAt = now() + 100000u;
    W.hangMs = 60000u;
    run(200);
    same("nothing is held", gFc.revoked + gFc.hangs, 0u);
    // As delivered, with the switch off, it is only counted.
    begin(kVooc);
    W.hangAt = now() + 20000u;
    W.hangMs = 12000u;
    size_t said = 0u;
    at(28000u, [&] { said = W.said.size(); });
    at(31900u, [&] { assert(W.said.size() == said && W.fw[kPropIclOrSusp] == 0 && logHas("THE CHARGING THREAD HANGS")); });
    run(60);
    same("only counted", gFc.hangs, 1u);
    same("not taken away", gFc.revoked, 0u);
    same("and then it goes on", W.sessions, 2u);
}

// A pump goes on although it was told to stop. Its watchdog is the only thing left: nobody may switch that off or feed it, and the charger's
// input comes back only when it has done its work.
static void testDeafPump() {
    const Adapter both[] = { kVooc, kPdPps };
    for (const Adapter kind : both) for (unsigned chip = kMaster; chip <= kSlave; ++chip) {
        begin(kind);
        at(20000u, [&] { assert(pumpOn(chip)); W.stuck[chip] = true; D.limit = 1u; });
        run(40);
        same("pumps on after a session", pumpOn(kMaster) || pumpOn(kSlave) ? 1u : 0u, 0u);
        same("stopped by the watchdog", W.watchdogs, 1u);
        same("input and pump at once", W.bothOn, 0u);
        assert(W.fw[kPropIclOrSusp] == -1 && logHas("NOT CONFIRMED as off"));
    }
    // The slave pump alone has to stop, because little current flows: the session does not go on with it.
    begin(kPdPps);
    uint32_t on = 1u;
    at(20000u, [] { assert(pumpOn(kSlave)); W.stuck[kSlave] = true; });
    at(60000u, [] { W.weak = true; });
    at(75000u, [&] { on = pumpOn(kSlave) ? 1u : 0u; });
    run(76);
    same("a slave pump that does not stop", on, 0u);
    same("input and slave pump at once", W.bothOn, 0u);
    assert(logHas("teardown: pps-slave-not-stopped"));
    // Without the guard nothing is read back, and the watchdog is switched off while the pump runs.
    begin(kVooc);
    opd2515_fastchg_switch_set(kOpdChargeGuards, 0u);
    at(20000u, [] { W.stuck[kMaster] = true; D.limit = 1u; });
    run(40);
    same("without the guard: input and pump at once", W.bothOn != 0u ? 1u : 0u, 1u);
    W.stuck[kMaster] = false;
}

// The message that switches the input off gets lost, once or always, or the firmware is slow or refuses: no pump starts next to the input.
static void testInputStaysOn() {
    const Adapter both[] = { kVooc, kPdPps };
    for (const Adapter kind : both) for (unsigned how = 0u; how < 4u; ++how) {
        begin(kind);
        // From the first message on that switches it off; the way back is not lost.
        at(1u, [&] { if (how == 0u) { W.lose = kPropIclOrSusp; W.loseTimes = 1u; } if (how == 1u) { W.lose = kPropIclOrSusp; W.loseTimes = 5u; } });
        if (how == 2u) W.answerMs = 280u;
        if (how == 3u) W.refuse = kPropIclOrSusp;
        uint32_t ma = 0u;
        at(20000u, [&] { ma = pumpedMa(); });
        run(30);
        same("a pump next to the input", W.bothOn, 0u);
        same("sessions", W.sessions, 1u);
        assert((how == 0u || how == 2u) == (ma >= 2000u));
        assert(logHas(kind == kVooc ? "teardown: input-not-off" : "teardown: pps-input-not-off") == (how == 1u || how == 3u));
        assert(gFaults == (how == 1u || how == 3u ? 1u : 0u));
    }
    begin(kVooc);
    opd2515_fastchg_switch_set(kOpdChargeGuards, 0u);
    W.lose = kPropIclOrSusp;
    W.loseTimes = 1u;
    run(20);
    same("without the guard: a pump next to the input", W.bothOn != 0u ? 1u : 0u, 1u);
}

// A fault of the master pump is told once, to whoever reads it first. True: the pump is off 0.6 s after a fault at this moment.
static bool faultStops(uint32_t guard, uint32_t ms) {
    begin(kVooc);
    opd2515_fastchg_switch_set(kOpdChargeGuards, guard);
    bool on = true;
    at(20000u + ms, [] { assert(pumpOn(kMaster)); W.flag0f = 0x40u; });   // the battery's voltage is too high
    at(20600u + ms, [&] { on = pumpOn(kMaster); });
    run(21);
    assert(on || W.bothOn == 0u);
    return !on;
}
static void testFaultSeenOnce() {
    uint32_t missed = 0u;
    for (uint32_t ms = 0u; ms < 460u; ++ms) {
        if (faultStops(0u, ms)) continue;
        missed++;                                                      // the look between two frames has taken it
        same("a pump with a fault", faultStops(1u, ms) ? 0u : 1u, 0u);
        assert(logHas("MASTER FAULT") && logHas("teardown: master-fault"));
    }
    assert(missed != 0u);
    for (uint32_t ms = 0u; ms < 460u; ms += 20u) same("a pump with a fault", faultStops(1u, ms) ? 0u : 1u, 0u);
}

// The adapter falls silent: 200 ms later the pumps stop. A thread that comes late has not heard silence.
static void testSilence() {
    begin(kVooc);
    uint32_t on = 1u, before = 0u;
    at(20000u, [] { assert(pumpOn(kMaster)); W.quiet = true; });
    at(20150u, [&] { before = pumpOn(kMaster) ? 1u : 0u; });
    at(20300u, [&] { on = pumpOn(kMaster) || pumpOn(kSlave) ? 1u : 0u; });
    run(22);
    same("150 ms of silence at most", before, 1u);
    same("pumps after 300 ms of silence", on, 0u);
    assert(logHas("teardown: silence") && W.fw[kPropIclOrSusp] == -1);
    for (uint32_t ms = 150u; ms < 900u; ms += 50u) {
        begin(kVooc);
        W.hangAt = now() + 20000u;
        W.hangMs = ms;
        run(40);
        same("sessions with a late thread", W.sessions, 1u);
        assert(W.hungAt != 0u && !logHas("silence"));
    }
}

// A command that does not exist gets no answer, as long as the pumps run. It is not the end either.
static void testOddCommand() {
    const uint8_t odd[] = { 0x0u, 0xeu, 0xfu };
    for (uint32_t guard = 0u; guard < 2u; ++guard) for (const uint8_t cmd : odd) {
        begin(kVooc);
        opd2515_fastchg_switch_set(kOpdChargeGuards, guard);
        uint32_t frames = 0u, answers = 0u;
        at(20000u, [&] { frames = W.frames; answers = W.answered; W.odd = cmd; });
        at(21000u, [&] { frames = W.frames - frames; answers = W.answered - answers; });
        run(30);
        same("frames without an answer", frames - answers, guard);
        same("sessions with an odd command", W.sessions, 1u);
    }
}

// The performance profile allows 43 C at the case where the balanced one allows 41 C. Charging goes by the stricter one.
static void testHeat() {
    const Adapter both[] = { kVooc, kPdPps };
    for (const Adapter kind : both) for (uint32_t guard = 0u; guard < 2u; ++guard) for (uint8_t profile = 0u; profile < 2u; ++profile) {
        begin(kind);
        opd2515_fastchg_switch_set(kOpdChargeGuards, guard);
        gProfile = profile;
        uint32_t cap = 0u;
        at(20000u, [] { gCaseDeciC = 420; });                          // the governor's own pressure stays 0
        at(25000u, [] { assert(gFc.sessionActive != 0u); });
        run(26);
        cap = logHas(kind == kVooc ? "p=1 shell" : "PPS THERM cap") ? 1u : 0u;
        same("charging limited by the balanced profile", cap, guard != 0u && profile == 1u ? 1u : 0u);
        gProfile = 0u;
        gCaseDeciC = 300;
    }
}

// The adapter calls the cable bad every time it charges. With the switch on it is asked once per supply of power.
static void testBadCable() {
    for (uint32_t hold = 0u; hold < 2u; ++hold) {
        begin(kVooc);
        opd2515_fastchg_switch_set(kOpdBadCableHold, hold);
        for (uint32_t ms = 10000u; ms < 400000u; ms += 1000u) at(ms, [] { if (pumpOn(kMaster)) W.odd = 9u; });
        uint32_t first = 0u, second = 0u;
        int32_t icl = 0;
        at(200000u, [&] { first = W.sessions; icl = W.fw[kPropIclOrSusp]; W.in = W.vbus = false; D.next = now(); });
        at(210000u, [] { W.in = W.vbus = true; D.next = now(); });
        at(400000u, [&] { second = W.sessions - first; });
        run(401);
        assert(hold == 0u ? first > 5u && second > 5u : first == 1u && second == 1u);
        assert((hold == 0u || icl == -1) && W.bothOn == 0u);
    }
}

// A plain 5 V charger, with the switch on.
static void beginPlain(uint32_t on = 1u) {
    begin(kPlain);
    W.fw[kPropIclOrSusp] = 500000;
    opd2515_fastchg_switch_set(kOpdPlainBoost, on);
}
static int32_t limitMa() { return W.fw[kPropIclOrSusp] < 0 ? 500 : W.fw[kPropIclOrSusp] / 1000; }
static void testPlainCharger() {
    int32_t ma = 0;
    // Off: the firmware's own.
    beginPlain(0u);
    run(300);
    assert(W.mostMa <= 0);
    // On: 2 A, and 0.5 A again when the thread ends.
    beginPlain();
    at(120000u, [&] { ma = limitMa(); assert(D.fast == 0u); });
    run(300);
    assert(ma == 2000 && W.mostMa == 2000 && limitMa() == 500 && W.bothOn == 0u);
    // The switch goes off meanwhile.
    beginPlain();
    at(120000u, [] { opd2515_fastchg_switch_set(kOpdPlainBoost, 0u); });
    at(122000u, [&] { ma = limitMa(); });
    run(300);
    assert(W.mostMa == 2000 && ma == 500);
    // The charge limit pauses charging: no step up, and no fast questions for as long as that lasts.
    beginPlain();
    D.limit = 1u;
    uint32_t fast = 1u;
    at(120000u, [&] { ma = limitMa(); fast = D.fast; });
    run(130);
    assert(ma == 500 && fast == 0u);
    // Unplugged, and the firmware takes no limit without a charger: it has gone back by itself, so nothing is asked for again and again.
    beginPlain();
    size_t gone = 0u, still = 0u;
    at(60000u, [&] { assert(limitMa() == 2000); W.in = W.vbus = false; W.fw[kPropIclOrSusp] = 500000; W.refuse = kPropIclOrSusp; D.next = now() + 20u; gone = W.said.size(); });
    at(100000u, [&] { still = W.said.size(); });
    run(101);
    for (size_t i = gone; i < still; ++i) assert(W.said[i].prop != kPropIclOrSusp);
    // It holds 1.6 A: VBUS gives way, or it switches off, once.
    for (unsigned how = 0u; how < 2u; ++how) {
        beginPlain();
        W.holdMa = 1600;
        W.collapses = how == 1u;
        at(600000u, [&] { ma = limitMa(); });
        run(601);
        assert(ma == 1500 && W.mostMa == 1750 && W.falls <= 1u);
    }
    // An answer gets lost, or every one to a limit: at the end nothing is left above 0.5 A, as far as the firmware listens.
    beginPlain();
    at(100000u, [] { W.lose = kPropIclOrSusp; W.loseTimes = 2u; opd2515_fastchg_switch_set(kOpdPlainBoost, 0u); });
    run(120);
    assert(limitMa() == 500);
    // Pulled, and a computer comes 2 s later: it is never asked for more than 0.5 A, nor for more than it offers.
    for (unsigned mac = 0u; mac < 2u; ++mac) {
        beginPlain();
        size_t from = 0u;
        at(60000u, [] { assert(limitMa() == 2000); W.in = W.vbus = false; W.fw[kPropIclOrSusp] = 500000; D.next = now() + 20u; });
        at(62000u, [&] { W.in = W.vbus = true; if (mac != 0u) W.kind = kMac; else W.usbPort = true; D.next = now() + 20u; from = W.said.size(); });
        run(200);
        for (size_t i = from; i < W.said.size(); ++i) assert(W.said[i].prop != kPropIclOrSusp || W.said[i].val <= (mac != 0u ? 3000000 : 500000));
        // The type changes without VBUS going away.
        beginPlain();
        at(60000u, [&] { W.usbPort = true; from = W.said.size(); });
        at(62000u, [&] { ma = limitMa(); });
        run(200);
        assert(ma == 500);
        for (size_t i = from; i < W.said.size(); ++i) assert(W.said[i].prop != kPropIclOrSusp || W.said[i].val <= 500000);
    }
    // A sleep: nothing is raised in a dark wake, and the limit is looked at again after it.
    beginPlain();
    at(8000u, [] { gDark = true; });
    at(60000u, [&] { ma = limitMa(); });
    at(60001u, [] { gDark = false; W.fw[kPropIclOrSusp] = 500000; });
    int32_t later = 0;
    at(120000u, [&] { later = limitMa(); });
    run(130);
    assert(ma < 2000 && later == 2000);
    // batt suspend: nobody writes a limit.
    beginPlain();
    size_t from = 0u, to = 0u;
    at(60000u, [&] { D.susp = 1u; W.fw[kPropIclOrSusp] = 0; });
    at(61000u, [&] { from = W.said.size(); });
    at(90000u, [&] { to = W.said.size(); D.susp = 0u; W.fw[kPropIclOrSusp] = -1; });
    at(120000u, [&] { later = limitMa(); });
    run(130);
    for (size_t i = from; i < to; ++i) assert(W.said[i].prop != kPropIclOrSusp);
    assert(later == 2000);
    // A PD charger and an OPPO one are charged as without the switch.
    const Adapter other[] = { kVooc, kPdPps, kPdFixed };
    for (const Adapter kind : other) {
        size_t said[2] = {};
        for (uint32_t on = 0u; on < 2u; ++on) {
            begin(kind);
            opd2515_fastchg_switch_set(kOpdPlainBoost, on);
            run(120);
            said[on] = W.said.size();
        }
        assert(said[0] == said[1]);
    }
}

static void testEverything() {
    testCharges();
    testComputer();
    testFaultsAreCounted();
    testUnanswered();
    testLateAnswers();
    testPumpsAreOver();
    testOffIsOff();
    testSleep();
    testSuspended();
    testTooMuch();
    testRouteAtStart();
    testAfterADeadKernel();
    assert(gSilence < 1500u);
    testHangs();
}

int main(int argc, char **) {
    gSay = argc > 1;
    setvbuf(stdout, nullptr, _IONBF, 0u);
    for (gGuards = 0u; gGuards < 2u; ++gGuards) testEverything();
    gGuards = 1u;
    testDeafPump();
    testInputStaysOn();
    testFaultSeenOnce();
    testSilence();
    testOddCommand();
    testHeat();
    testBadCable();
    testPlainCharger();
    if (gWrong != 0u) return 1;
    puts("fastchg_worker_host_test: OK");
    return 0;
}
